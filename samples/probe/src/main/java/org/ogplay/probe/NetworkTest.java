package org.ogplay.probe;

import android.app.Activity;
import android.graphics.Bitmap;
import android.net.ConnectivityManager;
import android.net.NetworkInfo;
import android.net.http.SslError;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.Gravity;
import android.view.ViewGroup;
import android.webkit.HttpAuthHandler;
import android.webkit.SslErrorHandler;
import android.webkit.ValueCallback;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.URL;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.http.HttpResponse;
import org.apache.http.client.methods.HttpGet;
import org.apache.http.impl.client.DefaultHttpClient;
import org.apache.http.params.HttpConnectionParams;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONTokener;

import static org.ogplay.probe.Probe.obj;

/** Network operations shared by the automatic probes and the interactive page. Only hosts are recorded, never full URLs. */
final class NetworkTest {
    static final String TAG = "OGNet";
    static final int REQUEST_TIMEOUT_MS = 10000;
    static final int PAGE_TIMEOUT_MS = 20000;
    private static final int FINISH_AFTER_ERROR_MS = 3000;
    private static final int BODY_LIMIT = 4 << 20;
    private static final Pattern TITLE = Pattern.compile("(?is)<title[^>]*>(.*?)</title>");

    private NetworkTest() {}

    static boolean connected(Activity activity) {
        ConnectivityManager manager = (ConnectivityManager) activity.getSystemService(Activity.CONNECTIVITY_SERVICE);
        NetworkInfo info = manager == null ? null : manager.getActiveNetworkInfo();
        return info != null && info.isConnected();
    }

    static JSONObject target(String address) throws Exception {
        URL url = new URL(address);
        return obj("scheme", url.getProtocol(), "host", url.getHost());
    }

    static void log(JSONObject row) throws JSONException {
        JSONObject failure = row.optJSONObject("exception");
        Log.i(TAG, obj("id", row.opt("id"), "status", row.opt("status"), "duration_ms", row.opt("duration_ms"),
                "exception", failure == null ? null : failure.opt("class"), "observed", row.opt("observed")).toString());
    }

    /** One direct request. A transport failure is kept as data, so both clients are always reported. */
    static final class Reply {
        int status = -1;
        byte[] body;
        Throwable failure;
        long elapsed;

        boolean ok() { return failure == null && status == 200 && body != null && body.length > 0; }

        String title() throws IOException {
            if (body == null) return null;
            Matcher match = TITLE.matcher(new String(body, "UTF-8"));
            return match.find() ? match.group(1).trim() : "";
        }

        JSONObject json() throws JSONException {
            return obj("status", status, "bytes", body == null ? -1 : body.length, "elapsed_ms", elapsed,
                    "failure", failure == null ? null : failure.getClass().getName());
        }
    }

    static Reply urlConnection(String address) {
        Reply reply = new Reply();
        long start = SystemClock.elapsedRealtime();
        HttpURLConnection connection = null;
        try {
            connection = (HttpURLConnection) new URL(address).openConnection();
            connection.setConnectTimeout(REQUEST_TIMEOUT_MS);
            connection.setReadTimeout(REQUEST_TIMEOUT_MS);
            connection.setUseCaches(false);
            reply.status = connection.getResponseCode();
            InputStream stream = reply.status >= 400 ? connection.getErrorStream() : connection.getInputStream();
            reply.body = stream == null ? new byte[0] : ProbeFiles.read(stream, BODY_LIMIT);
        } catch (Throwable failure) {
            reply.failure = failure;
        } finally {
            if (connection != null) connection.disconnect();
        }
        reply.elapsed = SystemClock.elapsedRealtime() - start;
        return reply;
    }

    static Reply httpClient(String address) {
        Reply reply = new Reply();
        long start = SystemClock.elapsedRealtime();
        DefaultHttpClient client = new DefaultHttpClient();
        try {
            HttpConnectionParams.setConnectionTimeout(client.getParams(), REQUEST_TIMEOUT_MS);
            HttpConnectionParams.setSoTimeout(client.getParams(), REQUEST_TIMEOUT_MS);
            HttpResponse response = client.execute(new HttpGet(address));
            reply.status = response.getStatusLine().getStatusCode();
            reply.body = response.getEntity() == null ? new byte[0] : ProbeFiles.read(response.getEntity().getContent(), BODY_LIMIT);
        } catch (Throwable failure) {
            reply.failure = failure;
        } finally {
            client.getConnectionManager().shutdown();
        }
        reply.elapsed = SystemClock.elapsedRealtime() - start;
        return reply;
    }

    /** API 19 HttpClient sends no SNI, so a public HTTPS server may reject it: that result is only recorded. */
    static Probe.Outcome direct(String address) throws Exception {
        boolean secure = address.regionMatches(true, 0, "https:", 0, 6);
        Reply connection = urlConnection(address);
        Reply client = httpClient(address);
        JSONObject observed = obj("target", target(address), "url_connection", connection.json(), "http_client", client.json(),
                "http_client_judged", !secure);
        Probe.Outcome outcome = new Probe.Checks().require("url_connection", connection.ok())
                .require("http_client", secure || client.ok())
                .outcome(observed, obj("status", 200), "The direct request returns a page");
        return new Probe.Outcome(outcome.status, outcome.observed, outcome.expected, outcome.message,
                connection.failure != null || secure ? connection.failure : client.failure);
    }

    /** Callbacks of one page load. Create and use on the UI thread, wait() on any other. */
    static final class Page {
        private final Handler main = new Handler(Looper.getMainLooper());
        private final CountDownLatch done = new CountDownLatch(1);
        private final JSONArray events = new JSONArray();
        private final long start = SystemClock.elapsedRealtime();
        private WebView web;
        private String title;
        private int error;
        private int sslError = -1;
        private boolean loaded;
        private boolean finished;
        private long elapsed = -1;

        private void event(String name) {
            if (elapsed < 0 && events.length() < 24) events.put((SystemClock.elapsedRealtime() - start) + "ms " + name);
        }

        private void finish(boolean success) {
            if (elapsed >= 0) return;
            loaded = success;
            elapsed = SystemClock.elapsedRealtime() - start;
            done.countDown();
        }

        private void failed() {
            main.postDelayed(new Runnable() {
                @Override public void run() { finish(false); }
            }, FINISH_AFTER_ERROR_MS);
        }

        private void open(Activity activity, ViewGroup container, String address) {
            web = new WebView(activity);
            if (container == null) {
                float density = activity.getResources().getDisplayMetrics().density;
                activity.addContentView(web, new FrameLayout.LayoutParams(Math.round(160 * density), Math.round(120 * density),
                        Gravity.RIGHT | Gravity.BOTTOM));
            } else {
                container.addView(web, new ViewGroup.LayoutParams(-1, -1));
            }
            web.getSettings().setJavaScriptEnabled(true);
            web.setWebViewClient(new WebViewClient() {
                @Override public void onPageStarted(WebView view, String url, Bitmap icon) { event("started"); }

                @Override public void onReceivedError(WebView view, int code, String description, String url) {
                    event("error " + code);
                    error = code;
                    failed();
                }

                @Override public void onReceivedHttpAuthRequest(WebView view, HttpAuthHandler handler, String host, String realm) {
                    event("http_auth " + host);
                    handler.cancel();
                }

                @Override public void onReceivedSslError(WebView view, SslErrorHandler handler, SslError problem) {
                    event("ssl_error " + problem.getPrimaryError());
                    sslError = problem.getPrimaryError();
                    handler.cancel();
                    failed();
                }

                @Override public void onPageFinished(WebView view, String url) {
                    event("finished");
                    finished = true;
                    // API 19 finishes a page whose certificate was refused without calling onReceivedError.
                    if (error != 0 || sslError >= 0) {
                        finish(false);
                        return;
                    }
                    view.evaluateJavascript("document.title", new ValueCallback<String>() {
                        @Override public void onReceiveValue(String value) {
                            try {
                                title = String.valueOf(new JSONTokener(value).nextValue());
                            } catch (JSONException failure) {
                                title = value;
                            }
                            finish(error == 0 && sslError < 0);
                        }
                    });
                }
            });
            web.loadUrl(address);
        }

        private void close() {
            if (web == null) return;
            web.stopLoading();
            ((ViewGroup) web.getParent()).removeView(web);
            web.destroy();
            web = null;
        }

        private JSONObject json() throws JSONException {
            return obj("loaded", loaded, "page_finished", finished, "error_code", error == 0 ? null : error,
                    "ssl_error", sslError < 0 ? null : sslError, "title", title,
                    "timed_out", elapsed < 0, "elapsed_ms", elapsed < 0 ? PAGE_TIMEOUT_MS : elapsed, "events", events);
        }

        boolean loaded() { return loaded; }
        boolean finished() { return finished; }
        int error() { return error; }
        String title() { return title; }
    }

    /** Loads a page and waits for it. With a container the view stays there until discard(). Not for the UI thread. */
    static Page load(final Activity activity, final ViewGroup container, final String address, JSONObject observed) throws Exception {
        final Page page = new Page();
        final Throwable[] failure = new Throwable[1];
        page.main.post(new Runnable() {
            @Override public void run() {
                try {
                    page.open(activity, container, address);
                } catch (Throwable problem) {
                    failure[0] = problem;
                    page.done.countDown();
                }
            }
        });
        page.done.await(PAGE_TIMEOUT_MS, TimeUnit.MILLISECONDS);
        final JSONObject[] result = new JSONObject[1];
        final CountDownLatch closed = new CountDownLatch(1);
        page.main.post(new Runnable() {
            @Override public void run() {
                try {
                    result[0] = page.json();
                    if (container == null) page.close();
                } catch (Throwable problem) {
                    if (failure[0] == null) failure[0] = problem;
                } finally {
                    closed.countDown();
                }
            }
        });
        if (!closed.await(5, TimeUnit.SECONDS)) throw new IOException("The UI thread did not report the page");
        if (failure[0] != null) throw new IOException("WebView failed", failure[0]);
        observed.put("webview", result[0]);
        return page;
    }

    static void discard(Page page) {
        if (page != null) page.close();
    }

    /** A page counts as broken only when a direct request reaches the same address. */
    static Probe.Outcome webView(Activity activity, String address) throws Exception {
        Reply reference = urlConnection(address);
        JSONObject observed = obj("target", target(address), "direct", reference.json());
        Page page = load(activity, null, address, observed);
        if (!reference.ok() && !page.loaded()) {
            return new Probe.Outcome("skip", observed, null, "The address is unreachable without WebView too", reference.failure);
        }
        observed.put("direct_title", reference.title());
        return new Probe.Checks().require("loaded", page.loaded())
                .require("same_title", reference.ok() ? reference.title().equals(page.title())
                        : page.title() != null && page.title().length() > 0)
                .outcome(observed, obj("loaded", true, "same_title", true), "WebView loads the page a direct request returns");
    }

    /** Serves one fixed page on guest loopback, as games do for bundled HTML and video caches. */
    static Probe.Outcome guestServer(Activity activity) throws Exception {
        final String title = "guest-" + Long.toHexString(System.nanoTime());
        final ServerSocket server = new ServerSocket(0, 8, InetAddress.getByAddress(new byte[] {127, 0, 0, 1}));
        Thread worker = new Thread("probe-http-server") {
            @Override public void run() {
                try {
                    byte[] body = ("<html><head><title>" + title + "</title></head><body>OGPlay Probe</body></html>").getBytes("UTF-8");
                    while (true) answer(server.accept(), body);
                } catch (IOException closed) {
                    // Closing the listener ends the server.
                }
            }
        };
        worker.setDaemon(true);
        worker.start();
        try {
            String address = "http://127.0.0.1:" + server.getLocalPort() + "/";
            Reply reference = urlConnection(address);
            JSONObject observed = obj("direct", reference.json(), "direct_title_matches", title.equals(reference.title()));
            Page page = load(activity, null, address, observed);
            return new Probe.Checks().require("direct", reference.ok() && title.equals(reference.title()))
                    .require("loaded", page.loaded()).require("same_title", title.equals(page.title()))
                    .outcome(observed, obj("loaded", true, "title", title), "WebView loads a page served by the game on 127.0.0.1");
        } finally {
            server.close();
        }
    }

    private static void answer(Socket client, byte[] body) {
        try {
            try {
                client.setSoTimeout(3000);
                InputStream input = client.getInputStream();
                for (int matched = 0, value; matched < 4 && (value = input.read()) >= 0;) {
                    matched = value == "\r\n\r\n".charAt(matched) ? matched + 1 : value == '\r' ? 1 : 0;
                }
                client.getOutputStream().write(("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=UTF-8\r\nContent-Length: "
                        + body.length + "\r\nConnection: close\r\n\r\n").getBytes("US-ASCII"));
                client.getOutputStream().write(body);
            } finally {
                client.close();
            }
        } catch (IOException ignored) {
            // An engine may drop a speculative connection; the page result decides.
        }
    }
}
