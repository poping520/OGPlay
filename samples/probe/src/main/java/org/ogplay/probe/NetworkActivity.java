package org.ogplay.probe;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.os.Bundle;
import android.os.Environment;
import android.os.SystemClock;
import android.text.InputType;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.ForegroundColorSpan;
import android.view.View;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import java.io.File;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.TreeMap;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import static org.ogplay.probe.Probe.obj;

/** Interactive network checks for any address, outside the probe session and its baseline. */
public final class NetworkActivity extends Activity {
    private static final int INK = 0xffedf3fa;
    private static final int MUTED = 0xffa6b5c4;
    private final TreeMap<String, JSONObject> results = new TreeMap<String, JSONObject>();
    private final List<Button> starters = new ArrayList<Button>();
    private final SpannableStringBuilder lines = new SpannableStringBuilder();
    private TextView state;
    private TextView output;
    private ScrollView scroll;
    private EditText address;
    private FrameLayout page;
    private NetworkTest.Page opened;
    private volatile boolean closed;

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(12), dp(6), dp(12), dp(4));
        root.setBackgroundColor(0xff111820);
        TextView title = text(20, INK);
        title.setText(R.string.network_test);
        root.addView(title);
        state = text(13, MUTED);
        root.addView(state);
        address = new EditText(this);
        address.setSingleLine(true);
        address.setTextSize(15);
        address.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        address.setText(getPreferences(MODE_PRIVATE).getString("address", NetworkProbes.HTTPS));
        root.addView(address, new LinearLayout.LayoutParams(-1, -2));

        LinearLayout samples = row(root);
        starters.add(button(samples, R.string.network_http, new Runnable() {
            public void run() { address.setText(NetworkProbes.HTTP); }
        }));
        starters.add(button(samples, R.string.network_https, new Runnable() {
            public void run() { address.setText(NetworkProbes.HTTPS); }
        }));
        LinearLayout actions = row(root);
        starters.add(button(actions, R.string.network_direct, new Runnable() {
            public void run() { start(manual(false)); }
        }));
        starters.add(button(actions, R.string.network_webview, new Runnable() {
            public void run() { start(manual(true)); }
        }));
        starters.add(button(actions, R.string.network_all, new Runnable() {
            public void run() {
                LinkedHashMap<String, Probe> checks = new LinkedHashMap<String, Probe>();
                NetworkProbes.register(checks, NetworkTest.connected(NetworkActivity.this) ? "allow" : "disabled");
                start(new ArrayList<Probe>(checks.values()));
            }
        }));
        output = text(13, INK);
        output.setText(R.string.network_hint);
        scroll = new ScrollView(this);
        scroll.addView(output);
        root.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));
        page = new FrameLayout(this);
        page.setVisibility(View.GONE);
        root.addView(page, new LinearLayout.LayoutParams(-1, 0, 1));
        LinearLayout footer = row(root);
        button(footer, R.string.back, new Runnable() {
            public void run() { finish(); }
        });
        button(footer, R.string.network_copy, new Runnable() {
            public void run() { copy(); }
        });
        setContentView(root);
        showState(null);
    }

    @Override protected void onDestroy() {
        closed = true;
        NetworkTest.discard(opened);
        opened = null;
        super.onDestroy();
    }

    /** A check of the typed address, or null after reporting that it is not a web address. */
    private List<Probe> manual(boolean webView) {
        final String target = address.getText().toString().trim();
        if (!target.matches("(?i)https?://[^/\\s]+.*")) {
            Toast.makeText(this, R.string.network_bad_url, Toast.LENGTH_LONG).show();
            return null;
        }
        getPreferences(MODE_PRIVATE).edit().putString("address", target).commit();
        List<Probe> checks = new ArrayList<Probe>();
        if (!webView) {
            checks.add(new NetworkProbes.Check("network.manual.direct", 45000) {
                @Override Outcome run(Activity activity) throws Exception { return NetworkTest.direct(target); }
            });
        } else {
            checks.add(new NetworkProbes.Check("network.manual.webview", 30000) {
                @Override Outcome run(Activity activity) throws Exception {
                    JSONObject observed = obj("target", NetworkTest.target(target));
                    final NetworkTest.Page loaded = NetworkTest.load(activity, page, target, observed);
                    runOnUiThread(new Runnable() {
                        @Override public void run() {
                            if (closed) NetworkTest.discard(loaded);
                            else opened = loaded;
                        }
                    });
                    return check(loaded.loaded(), observed, obj("loaded", true), "WebView finishes the page without an error");
                }
            });
        }
        return checks;
    }

    private void start(final List<Probe> checks) {
        if (checks == null) return;
        ((InputMethodManager) getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(address.getWindowToken(), 0);
        for (Button button : starters) button.setEnabled(false);
        NetworkTest.discard(opened);
        opened = null;
        page.setVisibility(checks.get(0).id.equals("network.manual.webview") ? View.VISIBLE : View.GONE);
        lines.clear();
        output.setText(lines);
        new Thread("probe-network") {
            @Override public void run() {
                for (final Probe check : checks) {
                    if (closed) return;
                    runOnUiThread(new Runnable() {
                        @Override public void run() { showState(getString(R.string.network_running, check.id)); }
                    });
                    record((NetworkProbes.Check) check, checks.size() == 1);
                }
                finished(save());
            }
        }.start();
    }

    private void record(NetworkProbes.Check check, final boolean detailed) {
        long start = SystemClock.elapsedRealtime();
        Probe.Outcome outcome;
        try {
            outcome = check.run(this);
        } catch (Throwable failure) {
            outcome = Probe.error(failure);
        }
        try {
            final JSONObject row = check.result(outcome, SystemClock.elapsedRealtime() - start);
            NetworkTest.log(row);
            synchronized (results) { results.put(check.id, row); }
            runOnUiThread(new Runnable() {
                @Override public void run() { append(row, detailed); }
            });
        } catch (JSONException impossible) {
            throw new IllegalStateException(impossible);
        }
    }

    private void append(JSONObject row, boolean detailed) {
        String status = row.optString("status");
        int begin = lines.length();
        lines.append(label(status)).append("  ").append(row.optString("id")).append("  ")
                .append(String.valueOf(row.optLong("duration_ms"))).append(" ms\n");
        lines.setSpan(new ForegroundColorSpan(ProbeActivity.color(status)), begin, lines.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        JSONObject exception = row.optJSONObject("exception");
        if (exception != null) lines.append(exception.optString("class")).append(": ").append(exception.optString("message")).append('\n');
        // A full check fits one screen when passes stay on one line; the copied results keep every value.
        if (detailed || !"pass".equals(status)) lines.append(String.valueOf(row.opt("observed"))).append("\n\n");
        output.setText(lines);
        scroll.post(new Runnable() {
            @Override public void run() { scroll.fullScroll(View.FOCUS_DOWN); }
        });
    }

    /** The report layout of the probe session, so the runner can diff it. */
    private JSONObject report() throws JSONException {
        JSONArray rows = new JSONArray();
        JSONObject summary = new JSONObject();
        synchronized (results) {
            summary.put("total", results.size());
            for (String status : Probe.STATUSES) summary.put(status, 0);
            for (JSONObject row : results.values()) {
                rows.put(row);
                summary.put(row.getString("status"), summary.getInt(row.getString("status")) + 1);
            }
        }
        return obj("schema", "ogplay.probe.report/1", "probe_version", ProbeSession.VERSION, "runs", 1,
                "environment", new JSONObject(), "summary", summary, "results", rows,
                "completed_at_ms", System.currentTimeMillis());
    }

    private Throwable save() {
        try {
            File directory = new File(Environment.getExternalStorageDirectory(), "OGPlayProbe");
            directory.mkdirs();
            ProbeFiles.atomic(new File(directory, "network.json"), ProbeFiles.encode(report()));
            return null;
        } catch (Throwable failure) {
            return failure;
        }
    }

    private void finished(final Throwable failure) {
        runOnUiThread(new Runnable() {
            @Override public void run() {
                if (closed) return;
                for (Button button : starters) button.setEnabled(true);
                showState(failure == null ? getString(R.string.network_saved)
                        : getString(R.string.network_save_failed, failure.toString()));
            }
        });
    }

    private void showState(String activity) {
        String connection = getString(NetworkTest.connected(this) ? R.string.network_connected : R.string.network_offline);
        state.setText(activity == null ? connection : connection + " · " + activity);
    }

    private void copy() {
        ClipboardManager clipboard = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        int message = R.string.clipboard_unavailable;
        if (clipboard != null) {
            try {
                clipboard.setPrimaryClip(ClipData.newPlainText("network.json", ProbeFiles.encode(report())));
                message = R.string.network_copied;
            } catch (JSONException impossible) {
                throw new IllegalStateException(impossible);
            }
        }
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show();
    }

    private String label(String status) {
        return getString(ProbeActivity.statusLabel(status));
    }

    private LinearLayout row(LinearLayout root) {
        LinearLayout row = new LinearLayout(this);
        row.setBaselineAligned(false);
        root.addView(row, new LinearLayout.LayoutParams(-1, -2));
        return row;
    }

    private Button button(LinearLayout row, int label, final Runnable callback) {
        Button button = new Button(this);
        button.setText(label);
        button.setTextSize(13);
        button.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View view) { callback.run(); }
        });
        row.addView(button, new LinearLayout.LayoutParams(0, dp(48), 1));
        return button;
    }

    private TextView text(int size, int color) {
        TextView text = new TextView(this);
        text.setTextSize(size);
        text.setTextColor(color);
        return text;
    }

    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }
}
