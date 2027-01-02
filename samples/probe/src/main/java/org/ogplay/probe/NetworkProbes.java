package org.ogplay.probe;

import android.app.Activity;
import android.os.SystemClock;
import android.webkit.WebViewClient;
import java.net.InetAddress;
import java.net.UnknownHostException;
import java.util.Map;
import org.json.JSONObject;

import static org.ogplay.probe.PhaseOne.add;
import static org.ogplay.probe.Probe.obj;

/** Opt-in probes: "allow" needs the public Internet, "disabled" needs a device without any connection. */
final class NetworkProbes {
    // A fixed titled page on both schemes. It still accepts TLS 1.0 under a root known to API 19, the most a real
    // Android 4.4 offers by default.
    private static final String HOST = "www.iana.org";
    static final String HTTP = "http://" + HOST + "/";
    static final String HTTPS = "https://" + HOST + "/";
    private static final String UNROUTED = "192.0.2.1";
    private static final int ENETUNREACH = 101;
    private static final int PROMPT_MS = 3000;
    private static final String CONNECTION = "Ljava/net/HttpURLConnection;.getResponseCode()I";
    private static final String CLIENT =
            "Lorg/apache/http/impl/client/DefaultHttpClient;.execute(Lorg/apache/http/client/methods/HttpUriRequest;)Lorg/apache/http/HttpResponse;";
    private static final String LOAD = "Landroid/webkit/WebView;.loadUrl(Ljava/lang/String;)V";
    private static final String FINISHED = "Landroid/webkit/WebViewClient;.onPageFinished(Landroid/webkit/WebView;Ljava/lang/String;)V";
    private static final String FAILED =
            "Landroid/webkit/WebViewClient;.onReceivedError(Landroid/webkit/WebView;ILjava/lang/String;Ljava/lang/String;)V";

    /** Needs an Activity only, so the interactive page runs the same checks without a session. */
    abstract static class Check extends Probe {
        Check(String id, int timeoutMs, String... api) { super(id, "network", "in_scope", false, timeoutMs, api); }

        abstract Outcome run(Activity activity) throws Exception;

        @Override final Outcome run(ProbeSession session) throws Exception {
            long start = SystemClock.elapsedRealtime();
            Outcome outcome = run(session.activity);
            NetworkTest.log(result(outcome, SystemClock.elapsedRealtime() - start));
            return outcome;
        }
    }

    static void register(Map<String, Probe> probes, String mode) {
        if ("allow".equals(mode)) online(probes);
        else if ("disabled".equals(mode)) offline(probes);
        else throw new IllegalArgumentException("Unknown network mode " + mode);
    }

    private static void online(Map<String, Probe> probes) {
        add(probes, new Check("network.dns", 15000,
                "Ljava/net/InetAddress;.getByName(Ljava/lang/String;)Ljava/net/InetAddress;", "getaddrinfo") {
            @Override Outcome run(Activity activity) throws Exception {
                InetAddress java = InetAddress.getByName(HOST);
                JSONObject bionic = connect(HOST, 80);
                String address = bionic.getString("address");
                return new Checks().require("java_address", !java.isLoopbackAddress() && !java.isAnyLocalAddress())
                        .require("native_address", bionic.getInt("getaddrinfo") == 0 && address.length() > 0
                                && !address.startsWith("127.") && !address.startsWith("0."))
                        .outcome(obj("host", HOST, "java", java.getHostAddress(), "native", address,
                                        "getaddrinfo", bionic.getInt("getaddrinfo")),
                                obj("resolved", true), "Java and Bionic resolve a public name");
            }
        });
        add(probes, new Check("network.tcp.native", 15000, "getaddrinfo", "connect", "poll", "getsockopt") {
            @Override Outcome run(Activity activity) throws Exception {
                JSONObject observed = connect(HOST, 80);
                return check(observed.getInt("result_errno") == 0, observed, obj("result_errno", 0),
                        "A nonblocking Bionic connect completes through poll");
            }
        });
        direct(probes, "network.http", HTTP);
        direct(probes, "network.https", HTTPS);
        page(probes, "network.webview.http", HTTP);
        page(probes, "network.webview.https", HTTPS);
        add(probes, new Check("network.webview.guest_server", 40000, LOAD, FINISHED) {
            @Override Outcome run(Activity activity) throws Exception { return NetworkTest.guestServer(activity); }
        });
    }

    private static void direct(Map<String, Probe> probes, String id, final String address) {
        add(probes, new Check(id, 45000, CONNECTION, CLIENT) {
            @Override Outcome run(Activity activity) throws Exception { return NetworkTest.direct(address); }
        });
    }

    private static void page(Map<String, Probe> probes, String id, final String address) {
        add(probes, new Check(id, 50000, LOAD, FINISHED) {
            @Override Outcome run(Activity activity) throws Exception { return NetworkTest.webView(activity, address); }
        });
    }

    private static void offline(Map<String, Probe> probes) {
        add(probes, new Check("network.offline.state", 5000,
                "Landroid/net/ConnectivityManager;.getActiveNetworkInfo()Landroid/net/NetworkInfo;") {
            @Override Outcome run(Activity activity) throws Exception {
                boolean connected = NetworkTest.connected(activity);
                return check(!connected, obj("connected", connected), obj("connected", false), "No network is connected");
            }
        });
        add(probes, new Check("network.offline.dns", 20000,
                "Ljava/net/InetAddress;.getByName(Ljava/lang/String;)Ljava/net/InetAddress;", "getaddrinfo") {
            @Override Outcome run(Activity activity) throws Exception {
                long start = SystemClock.elapsedRealtime();
                String java;
                try {
                    java = InetAddress.getByName(HOST).getHostAddress();
                } catch (UnknownHostException expected) {
                    java = expected.getClass().getName();
                }
                int bionic = connect(HOST, 80).getInt("getaddrinfo");
                long elapsed = SystemClock.elapsedRealtime() - start;
                return new Checks().require("java", UnknownHostException.class.getName().equals(java))
                        .require("native", bionic != 0).require("prompt", elapsed < PROMPT_MS)
                        .outcome(obj("java", java, "getaddrinfo", bionic, "elapsed_ms", elapsed),
                                obj("java", UnknownHostException.class.getName(), "elapsed_below_ms", PROMPT_MS),
                                "Names fail to resolve without waiting for a timeout");
            }
        });
        add(probes, new Check("network.offline.tcp", 20000, "connect") {
            @Override Outcome run(Activity activity) throws Exception {
                JSONObject observed = connect(UNROUTED, 80);
                return check(observed.getInt("result_errno") == ENETUNREACH, observed, obj("result_errno", ENETUNREACH),
                        "An external connect reports ENETUNREACH");
            }
        });
        add(probes, new Check("network.offline.http", 45000, CONNECTION, CLIENT) {
            @Override Outcome run(Activity activity) throws Exception {
                NetworkTest.Reply connection = NetworkTest.urlConnection(HTTP);
                NetworkTest.Reply client = NetworkTest.httpClient(HTTP);
                return new Checks().require("url_connection", connection.failure instanceof UnknownHostException)
                        .require("http_client", client.failure instanceof UnknownHostException)
                        .require("prompt", connection.elapsed < PROMPT_MS && client.elapsed < PROMPT_MS)
                        .outcome(obj("url_connection", connection.json(), "http_client", client.json()),
                                obj("failure", UnknownHostException.class.getName(), "elapsed_below_ms", PROMPT_MS),
                                "Both HTTP clients report an unknown host at once");
            }
        });
        add(probes, new Check("network.offline.webview", 40000, LOAD, FAILED, FINISHED) {
            @Override Outcome run(Activity activity) throws Exception {
                JSONObject observed = obj("target", NetworkTest.target(HTTPS));
                NetworkTest.Page page = NetworkTest.load(activity, null, HTTPS, observed);
                return new Checks().require("not_loaded", !page.loaded())
                        .require("host_lookup", page.error() == WebViewClient.ERROR_HOST_LOOKUP)
                        // Chromium 30 follows a failed main frame with onPageFinished; apps close their spinners there.
                        .require("page_finished", page.finished())
                        .outcome(observed, obj("error_code", WebViewClient.ERROR_HOST_LOOKUP, "page_finished", true),
                                "WebView reports ERROR_HOST_LOOKUP and finishes the page");
            }
        });
    }

    private static JSONObject connect(String host, int port) throws Exception {
        NativeProbe.load();
        return new JSONObject(NativeProbe.connectHost(host, port, NetworkTest.REQUEST_TIMEOUT_MS));
    }
}
