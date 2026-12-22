package org.ogplay.probe;

import android.app.Activity;
import android.content.Intent;
import android.content.res.AssetManager;
import android.opengl.GLES20;
import android.opengl.GLSurfaceView;
import android.os.Bundle;
import android.util.Log;
import android.view.View;
import android.view.WindowManager;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Probe 3D: a city above the clouds under attack, a 2400-frame loop with a fixed workload used as
 * OGPlay's 3D performance baseline. Outside the probe test-ID/baseline protocol. Java runs the
 * GLSurfaceView loop, the drone swarm, statistics and the HUD; libogbench runs Lua game scripts, the
 * native simulation (Bullet, Detour, generated code) on its own thread, OpenSL audio and the GL passes.
 */
public final class BenchActivity extends Activity {
    private GLSurfaceView view;

    static Intent previewIntent(Activity activity, JSONObject config) throws JSONException {
        Intent intent = new Intent(activity, BenchActivity.class);
        intent.putExtra("hud", config.optString("hud", "compact"));
        int suite = config.optInt("suite", 0);
        if (suite > 0) return intent.putExtra("suite", suite);
        int frame = config.getInt("frame");
        if (frame < 0 || frame >= BenchNative.LOOP_FRAMES) throw new JSONException("Invalid preview frame");
        intent.putExtra("frame", frame);
        JSONArray next = config.optJSONArray("next");
        if (next != null) {
            int[] frames = new int[next.length()];
            for (int i = 0; i < frames.length; i++) {
                int n = next.getInt(i);
                if (n <= frame || n >= BenchNative.LOOP_FRAMES) throw new JSONException("Invalid preview sequence");
                frames[i] = frame = n;
            }
            intent.putExtra("next", frames);
        }
        return intent;
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        BenchNative.load();
        view = new GLSurfaceView(this);
        view.setEGLContextClientVersion(2);
        view.setEGLConfigChooser(8, 8, 8, 8, 16, 0);
        int frame = getIntent().getIntExtra("frame", -1);
        final Scene scene = new Scene(view, getAssets(), getIntent().getStringExtra("hud"), frame,
                getIntent().getIntExtra("suite", 0));
        view.setRenderer(scene);
        if (frame >= 0) {
            view.setRenderMode(GLSurfaceView.RENDERMODE_WHEN_DIRTY);
            final int[] next = getIntent().getIntArrayExtra("next");
            if (next != null)
                view.setOnClickListener(new View.OnClickListener() {
                    private int index;

                    @Override
                    public void onClick(View v) {
                        if (index < next.length) {
                            scene.target = next[index++];
                            view.requestRender();
                        }
                    }
                });
        }
        setContentView(view);
    }

    @Override protected void onResume() {
        super.onResume();
        BenchNative.pause(false);
        view.onResume();
    }

    @Override protected void onPause() {
        view.onPause();
        BenchNative.pause(true);
        super.onPause();
    }

    private static final class Scene implements GLSurfaceView.Renderer {
        private static final String TAG = "OGBench";
        private static final long WINDOW_NS = 500000000L;
        private static final long LOG_NS = 1000000000L;
        private static final String[] SHOTS = {"Clouds", "City", "Plaza", "Descent", "Lift-off", "Dogfight", "Skyway",
            "Shield"};
        private static final String[] SUBTITLES = {"", "AETHERIA  ABOVE THE CLOUDS", "ORBITAL ROUTE 9  INBOUND",
            "CROWN PLAZA  06:42", "UNKNOWN VESSEL  BEARING 000", "GUARDIAN WING  SCRAMBLE", "ELEVATOR AIRSPACE",
            "SKYWAY 3  DIRECT HIT", ""};
        private static final String[] STAGES = {"Lua", "Physics", "AI", "Anim", "Particles", "Cull", "Wait", "Upload",
            "Shadow", "Scene", "Blend", "Post", "Java"};
        private static final String[] STAGE_KEYS = {"lua", "physics", "ai", "anim", "particles", "cull", "wait"};
        private static final int[] STAGE_COLORS = {0xff7de07d, 0xff6ab0ff, 0xff4fd6c8, 0xffc58aff, 0xffffb35a, 0xffffe066,
            0xff8a8a8a, 0xff7a9aff, 0xffe06a9a, 0xffff6a6a, 0xffffa0a0, 0xffb0e0ff, 0xfff0a0ff};
        private static final String[] SUITE = {"script", "physics", "crowd", "animation", "particles", "codegen"};

        private final GLSurfaceView view;
        private final AssetManager assets;
        private final String hudMode;
        private volatile int target;
        private final BenchDrones drones = new BenchDrones();
        private final float[] droneState = new float[BenchDrones.COUNT * 6];
        private final float[] stats = new float[BenchNative.COUNT];
        private final float[] map = new float[BenchNative.MAP_FLOATS];
        private final BenchHud hud = new BenchHud();
        private int frame, width, height;
        private final int suitePasses;
        private int suiteStep;
        private final double[][] suiteMs = new double[SUITE.length][];
        private String error;

        // Live window and per-pass statistics.
        private long last = -1, windowStart, lastLog;
        private int windowFrames;
        private long windowWorst;
        private float fps, frameMs, worstMs, javaMs, javaLogicMs;
        private final float[] stageMs = new float[STAGES.length];
        private long passStart = -1;
        private int pass, passFrames;
        private final float[] passTimes = new float[BenchNative.LOOP_FRAMES];
        private final double[] shotTime = new double[8];
        private final int[] shotFrames = new int[8];
        private float lastPassFps = -1, lastPassP50, lastPassP95, lastPassP99;
        private final float[] lastShotFps = new float[8];
        private final List<Float> passHistory = new ArrayList<Float>();

        Scene(GLSurfaceView view, AssetManager assets, String hudMode, int target, int suite) {
            this.view = view;
            this.assets = assets;
            this.hudMode = hudMode;
            this.target = target;
            this.suitePasses = suite;
        }

        @Override public void onSurfaceCreated(GL10 unused, EGLConfig config) {
            hud.create();
            error = BenchNative.init(assets);
            if (error != null) Log.e(TAG, error);
            last = -1;
        }

        @Override public void onSurfaceChanged(GL10 unused, int w, int h) {
            width = w;
            height = h;
            if (error == null) BenchNative.resize(w, h);
        }

        @Override public void onDrawFrame(GL10 unused) {
            long now = System.nanoTime();
            if (error != null) {
                hud.begin(width, height);
                hud.setColor(1, 0.4f, 0.4f, 1);
                hud.text("3D benchmark failed: " + error, 24, 60, 24);
                hud.end();
                return;
            }
            if (suitePasses > 0) {
                runSuite();
                return;
            }
            int requested = target;
            if (requested >= 0) {
                preview(requested);
                return;
            }
            measure(now);
            long t0 = System.nanoTime();
            drones.step(frame, droneState);
            long t1 = System.nanoTime();
            BenchNative.frame(frame, droneState, BenchDrones.COUNT, stats, map);
            long t2 = System.nanoTime();
            drawHud();
            long t3 = System.nanoTime();
            javaLogicMs = (t1 - t0) / 1e6f;
            javaMs = (t1 - t0 + t3 - t2) / 1e6f;
            frame++;
        }

        /** One subsystem per frame, so the results on screen follow the run; medians are logged at the end. */
        private void runSuite() {
            int total = SUITE.length * suitePasses;
            if (suiteStep < total) {
                int index = suiteStep % SUITE.length;
                if (suiteMs[index] == null) suiteMs[index] = new double[suitePasses];
                suiteMs[index][suiteStep / SUITE.length] = BenchNative.suite(index);
                if (++suiteStep == total) {
                    StringBuilder line = new StringBuilder();
                    for (int i = 0; i < SUITE.length; i++)
                        line.append(String.format(Locale.US, ",\"%s_ms\":%.2f", SUITE[i], median(suiteMs[i], suitePasses)));
                    Log.i(TAG, String.format(Locale.US,
                            "{\"schema\":\"ogplay.bench/3\",\"kind\":\"suite\",\"workload\":%d,\"passes\":%d%s}",
                            BenchNative.WORKLOAD_VERSION, suitePasses, line));
                }
            }
            GLES20.glClearColor(0.02f, 0.03f, 0.07f, 1);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            hud.begin(width, height);
            float unit = Math.max(0.6f, height / 720f), y = 90 * unit;
            hud.setColor(1, 0.85f, 0.4f, 1);
            hud.text("PROBE 3D  CPU SUITE  " + suiteStep + "/" + total, 60 * unit, y, 28 * unit);
            hud.setColor(0.9f, 0.95f, 1, 1);
            for (int i = 0; i < SUITE.length; i++) {
                int done = suiteStep / SUITE.length + (i < suiteStep % SUITE.length ? 1 : 0);
                y += 48 * unit;
                hud.text(SUITE[i], 60 * unit, y, 24 * unit);
                hud.text(done == 0 ? "-" : String.format(Locale.US, "%.1f ms", median(suiteMs[i], done)), 300 * unit, y,
                        24 * unit);
            }
            hud.end();
        }

        private static double median(double[] values, int count) {
            double[] sorted = Arrays.copyOf(values, count);
            Arrays.sort(sorted);
            return sorted[count / 2];
        }

        private void preview(final int requested) {
            while (frame < requested) {
                drones.step(frame, droneState);
                BenchNative.frame(frame++, droneState, BenchDrones.COUNT, null, null);
            }
            // A surface redraw reuses the completed native packet and the same drone state.
            if (frame == requested) drones.step(frame++, droneState);
            BenchNative.frame(requested, droneState, BenchDrones.COUNT, stats, map);
            drawHud();
            int glError = GLES20.glGetError();
            if (glError != GLES20.GL_NO_ERROR || stats[BenchNative.TITLE] < 0) {
                Log.e("OGBenchShot", "failed frame=" + requested + " gl=" + glError);
                return;
            }
            // GLThread processes queued events after swapping this frame.
            final int shot = (int)stats[BenchNative.SHOT] + 1;
            view.queueEvent(new Runnable() {
                @Override
                public void run() {
                    Log.i("OGBenchShot", "frame=" + requested + " shot=" + shot);
                }
            });
        }

        private void measure(long now) {
            if (last < 0) {
                last = windowStart = lastLog = now;
                if (passStart < 0) {
                    passStart = now;
                    pass = 1;
                }
                return;
            }
            long delta = now - last;
            last = now;
            windowFrames++;
            if (delta > windowWorst) windowWorst = delta;
            // The stats of the previous frame describe the frame that just finished.
            int loopFrame = (int) stats[BenchNative.LOOP_FRAME];
            int shot = Math.max(0, Math.min(7, (int) stats[BenchNative.SHOT]));
            if (passStart >= 0) {
                if (passFrames < passTimes.length) passTimes[passFrames] = delta / 1e6f;
                passFrames++;
                shotTime[shot] += delta / 1e9;
                shotFrames[shot]++;
            }
            if (loopFrame == BenchNative.LOOP_FRAMES - 1) finishPass(now);
            long span = now - windowStart;
            if (span >= WINDOW_NS) {
                fps = windowFrames * 1e9f / span;
                frameMs = span / 1e6f / windowFrames;
                worstMs = windowWorst / 1e6f;
                windowStart = now;
                windowFrames = 0;
                windowWorst = 0;
            }
            float gl = 0;
            for (int i = 0; i < STAGES.length; i++) {
                float value = i < BenchNative.STAGE_COUNT ? stats[BenchNative.STAGES + i] : javaMs;
                if (i >= STAGE_KEYS.length && i < BenchNative.STAGE_COUNT) gl += value;
                stageMs[i] = stageMs[i] * 0.9f + value * 0.1f;
            }
            if (now - lastLog >= LOG_NS) {
                lastLog = now;
                StringBuilder stages = new StringBuilder();
                for (int i = 0; i < STAGE_KEYS.length; i++)
                    stages.append(String.format(Locale.US, "\"%s_ms\":%.2f,", STAGE_KEYS[i], stats[BenchNative.STAGES + i]));
                Log.i(TAG, String.format(Locale.US,
                        "{\"schema\":\"ogplay.bench/3\",\"kind\":\"second\",\"workload\":%d,\"frame\":%d,\"pass\":%d,"
                                + "\"shot\":%d,\"fps\":%.2f,\"frame_ms\":%.2f,\"worst_ms\":%.2f,%s\"gl_ms\":%.2f,"
                                + "\"java_ms\":%.2f,\"draws\":%d,\"gl_calls\":%d,\"triangles\":%d,\"upload_kb\":%d,"
                                + "\"lua_kb\":%d,\"particles\":%d,\"bodies\":%d,\"code_patches\":%d,"
                                + "\"audio_underruns\":%d,\"width\":%d,\"height\":%d}",
                        BenchNative.WORKLOAD_VERSION, frame, pass, shot + 1, fps, frameMs, worstMs, stages, gl, javaMs,
                        (int) stats[BenchNative.DRAWS], (int) stats[BenchNative.GL_CALLS],
                        (int) stats[BenchNative.TRIANGLES], (int) stats[BenchNative.UPLOAD_BYTES] / 1024,
                        (int) stats[BenchNative.LUA_KB], (int) stats[BenchNative.PARTICLE_COUNT],
                        (int) stats[BenchNative.BODIES], (int) stats[BenchNative.PATCHES],
                        (int) stats[BenchNative.UNDERRUNS], width, height));
            }
        }

        /** Closes one loop as a pass; pass 1 includes start-up and JIT warm-up and is reported as warm-up. */
        private void finishPass(long now) {
            if (passStart >= 0 && passFrames > 0) {
                float seconds = (now - passStart) / 1e9f;
                float passFps = passFrames / seconds;
                float[] sorted = Arrays.copyOf(passTimes, Math.min(passFrames, passTimes.length));
                Arrays.sort(sorted);
                lastPassP50 = sorted[sorted.length / 2];
                lastPassP95 = sorted[(int) (sorted.length * 0.95f)];
                lastPassP99 = sorted[(int) (sorted.length * 0.99f)];
                StringBuilder shots = new StringBuilder();
                for (int i = 0; i < 8; i++) {
                    lastShotFps[i] = shotTime[i] > 0 ? (float) (shotFrames[i] / shotTime[i]) : 0;
                    shots.append(i == 0 ? "" : ",").append(String.format(Locale.US, "%.2f", lastShotFps[i]));
                }
                lastPassFps = passFps;
                passHistory.add(passFps);
                Log.i(TAG, String.format(Locale.US,
                        "{\"schema\":\"ogplay.bench/3\",\"kind\":\"pass\",\"workload\":%d,\"pass\":%d,\"warmup\":%b,"
                                + "\"frames\":%d,\"seconds\":%.3f,\"fps\":%.2f,\"p50_ms\":%.2f,\"p95_ms\":%.2f,"
                                + "\"p99_ms\":%.2f,\"shot_fps\":[%s],\"width\":%d,\"height\":%d}",
                        BenchNative.WORKLOAD_VERSION, pass, pass == 1, passFrames, seconds, passFps, lastPassP50,
                        lastPassP95, lastPassP99, shots, width, height));
            }
            pass++;
            passStart = now;
            passFrames = 0;
            Arrays.fill(shotTime, 0);
            Arrays.fill(shotFrames, 0);
        }

        private float score() {
            // Mean of the completed passes after the warm-up pass.
            float sum = 0;
            int n = 0;
            for (int i = 1; i < passHistory.size(); i++) {
                sum += passHistory.get(i);
                n++;
            }
            return n == 0 ? -1 : sum / n;
        }

        /** Heading-up radar around the camera, 3 km across. */
        private void drawMinimap(BenchHud h, float unit) {
            float radius = 62 * unit;
            float cx = width - radius - 24 * unit, cy = radius + 18 * unit;
            h.setColor(0, 0, 0, 0.5f);
            h.rect(cx - radius, cy - radius, radius * 2, radius * 2);
            h.setColor(0.3f, 1, 0.9f, 0.35f);
            h.rect(cx - radius, cy, radius * 2, unit);
            h.rect(cx, cy - radius, unit, radius * 2);
            float camX = map[0], camZ = map[1], yaw = map[2];
            float cos = (float) Math.cos(yaw), sin = (float) Math.sin(yaw), scale = radius / 1500f;
            int count = Math.min((int) map[3], (map.length - 4) / 3);
            for (int i = 0; i < count; i++) {
                int o = 4 + i * 3;
                float dx = map[o] - camX, dz = map[o + 1] - camZ;
                // Forward (sin, cos) points up the radar; in GL's right-handed frame right is (-cos, sin).
                float rx = (dz * sin - dx * cos) * scale, ry = -(dx * sin + dz * cos) * scale;
                if (rx * rx + ry * ry > radius * radius) continue;
                int kind = (int) map[o + 2];
                float s = (kind == 1 ? 1.0f : 1.75f) * unit;
                if (kind == 0) h.setColor(0.3f, 0.8f, 1, 0.8f);
                else if (kind == 1) h.setColor(0.9f, 0.9f, 0.9f, 0.6f);
                else if (kind == 2) h.setColor(0.4f, 0.6f, 1, 1);
                else h.setColor(1, 0.8f, 0.2f, 1);
                h.rect(cx + rx - s, cy + ry - s, s * 2, s * 2);
            }
            h.setColor(1, 0.3f, 0.8f, 1);
            h.rect(cx - 3 * unit, cy - 3 * unit, 6 * unit, 6 * unit);
        }

        private void drawHud() {
            if ("off".equals(hudMode)) return;
            BenchHud h = hud;
            h.begin(width, height);
            float unit = Math.max(0.6f, height / 720f);
            float x = 22 * unit, y = 18 * unit;
            boolean full = "full".equals(hudMode);
            boolean preview = target >= 0;
            String rate =
                preview ? "Frame " + (int)stats[BenchNative.LOOP_FRAME] : String.format(Locale.US, "%.1f FPS", fps);
            float score = score();
            String scoreText = preview ? SHOTS[(int)stats[BenchNative.SHOT]]
                               : score < 0
                                   ? (pass <= 1 ? "pass 1 warming up" : "pass " + pass)
                                   : String.format(Locale.US, "score %.1f  (%d passes)", score, passHistory.size() - 1);
            if (full) {
                drawPanel(h, unit, x, y, rate, scoreText, preview);
                drawMinimap(h, unit);
            } else {
                float top = 12 * unit, size = 18 * unit;
                h.setColor(0.01f, 0.025f, 0.06f, 0.6f);
                h.rect(x, top, h.measure(rate, size) + h.measure(scoreText, size) + 44 * unit, 28 * unit);
                h.setColor(0.2f, 0.91f, 0.97f, 1);
                h.rect(x, top + 6 * unit, 3 * unit, 16 * unit);
                h.setColor(0.92f, 0.96f, 1, 1);
                float end = h.text(rate, x + 12 * unit, top + 20 * unit, size);
                h.setColor(1, 0.78f, 0.42f, 1);
                h.text(scoreText, end + 18 * unit, top + 20 * unit, size);
            }
            if ((int) stats[BenchNative.SHOT] == 5) drawTargets(h, unit);
            drawSubtitle(h, unit);
            float title = stats[BenchNative.TITLE];
            if (title < 0) {
                h.setColor(1, 0.4f, 0.4f, 1);
                h.text("Lua script error, see log", x, height - 30 * unit, 20 * unit);
            } else if (title > 0.01f) {
                float left = width * 0.085f, baseline = height * 0.40f;
                float scale = Math.min(unit, width / 1050f);
                h.setColor(0.015f, 0.02f, 0.12f, 0.72f * title);
                h.text("OGPLAY", left + 2 * scale, baseline + 3 * scale, 84 * scale);
                h.setColor(1, 1, 1, title);
                h.text("OGPLAY", left, baseline, 84 * scale);
                h.setColor(0.25f, 1, 0.98f, title);
                h.rect(left + 5 * scale, baseline + 24 * scale, 48 * scale, 3 * scale);
                h.text("P R O B E   3 D", left + 64 * scale, baseline + 34 * scale, 23 * scale);
            }
            h.end();
        }

        private void drawPanel(BenchHud h, float unit, float x, float y, String rate, String scoreText,
                               boolean preview) {
            // Performance panel.
            h.setColor(0, 0, 0, 0.55f);
            h.rect(x - 10 * unit, y, 430 * unit, 352 * unit);
            h.setColor(1, 1, 1, 1);
            h.text(rate, x, y + 40 * unit, preview ? 24 * unit : 36 * unit);
            h.setColor(1, 0.85f, 0.4f, 1);
            h.text(scoreText, x + 190 * unit, y + 38 * unit, 18 * unit);
            h.setColor(0.85f, 0.9f, 1, 1);
            h.text(String.format(Locale.US, "%.1f ms  worst %.1f  p95 %.1f", frameMs, worstMs, lastPassP95), x,
                    y + 66 * unit, 17 * unit);
            h.text(String.format(Locale.US, "draws %d  gl %d  tris %dk  up %dkB",
                    (int) stats[BenchNative.DRAWS], (int) stats[BenchNative.GL_CALLS],
                    (int) stats[BenchNative.TRIANGLES] / 1000, (int) stats[BenchNative.UPLOAD_BYTES] / 1024),
                    x, y + 90 * unit, 17 * unit);
            h.text(String.format(Locale.US, "lua %dkB  particles %d  bodies %d",
                    (int) stats[BenchNative.LUA_KB], (int) stats[BenchNative.PARTICLE_COUNT],
                    (int) stats[BenchNative.BODIES]), x, y + 114 * unit, 17 * unit);
            // Stage bars, scaled to 33 ms.
            float by = y + 132 * unit;
            for (int i = 0; i < STAGES.length; i++) {
                float row = by + (i % 7) * 22 * unit;
                float col = x + (i / 7) * 205 * unit;
                int c = STAGE_COLORS[i];
                h.setColor(((c >> 16) & 255) / 255f, ((c >> 8) & 255) / 255f, (c & 255) / 255f, 0.9f);
                h.rect(col + 74 * unit, row + 4 * unit, Math.min(stageMs[i] / 33f, 1f) * 80 * unit, 12 * unit);
                h.setColor(0.9f, 0.9f, 0.95f, 1);
                h.text(STAGES[i], col, row + 16 * unit, 14 * unit);
                h.text(String.format(Locale.US, "%.1f", stageMs[i]), col + 158 * unit, row + 16 * unit, 14 * unit);
            }
            // Per-shot FPS of the last pass.
            float sy = by + 160 * unit;
            int current = (int) stats[BenchNative.SHOT];
            for (int i = 0; i < 8; i++) {
                float col = x + (i % 4) * 102 * unit, row = sy + (i / 4) * 22 * unit;
                if (i == current) h.setColor(1, 0.85f, 0.4f, 1);
                else h.setColor(0.7f, 0.75f, 0.85f, 1);
                String value = lastShotFps[i] > 0 ? String.format(Locale.US, "%.0f", lastShotFps[i]) : "-";
                h.text(SHOTS[i].substring(0, Math.min(5, SHOTS[i].length())) + " " + value, col, row + 16 * unit,
                        14 * unit);
            }
        }

        private void drawTargets(BenchHud h, float unit) {
            // Target brackets.
            int targets = (int) stats[BenchNative.TARGETS];
            for (int i = 0; i < targets; i++) {
                int o = BenchNative.TARGET_DATA + i * 4;
                float tx = stats[o] * width, ty = stats[o + 1] * height, distance = stats[o + 2];
                int id = (int) stats[o + 3];
                if (id > 2 || distance > 2500) continue;
                float s = Math.max(10 * unit, Math.min(40 * unit, 900 * unit / Math.max(distance, 1)));
                if (id == 1) h.setColor(0.4f, 0.85f, 1, 0.8f);
                else h.setColor(1, 0.35f, 0.2f, 0.9f);
                float t = 2 * unit;
                h.rect(tx - s, ty - s, s * 0.5f, t);
                h.rect(tx - s, ty - s, t, s * 0.5f);
                h.rect(tx + s * 0.5f, ty - s, s * 0.5f, t);
                h.rect(tx + s - t, ty - s, t, s * 0.5f);
                h.rect(tx - s, ty + s - t, s * 0.5f, t);
                h.rect(tx - s, ty + s * 0.5f, t, s * 0.5f);
                h.rect(tx + s * 0.5f, ty + s - t, s * 0.5f, t);
                h.rect(tx + s - t, ty + s * 0.5f, t, s * 0.5f);
                String label = id == 1 ? "WING" : "RAIDER";
                h.text(String.format(Locale.US, "%s %dm", label, (int) distance), tx + s + 4 * unit, ty - s + 12 * unit,
                        12 * unit);
            }
        }

        /** Location caption that slides in at the start of a shot. */
        private void drawSubtitle(BenchHud h, float unit) {
            int subtitle = (int) stats[BenchNative.SUBTITLE];
            if (subtitle <= 0 || subtitle >= SUBTITLES.length || SUBTITLES[subtitle].length() == 0) return;
            float t = (stats[BenchNative.LOOP_FRAME] % 300) / 60f;
            float alpha = Math.max(0, Math.min(1, Math.min((t - 0.4f) * 2.5f, (3.8f - t) * 2f))) * (1 - stats[BenchNative.FADE]);
            if (alpha <= 0) return;
            float size = 22 * unit, x = 44 * unit - 14 * unit * (1 - alpha), y = height - 48 * unit;
            h.setColor(0, 0.02f, 0.06f, 0.55f * alpha);
            h.text(SUBTITLES[subtitle], x + 14 * unit + 1.5f * unit, y + 1.5f * unit, size);
            h.setColor(1, 0.72f, 0.35f, alpha);
            h.rect(x, y - 18 * unit, 4 * unit, 22 * unit);
            h.setColor(1, 1, 1, alpha);
            h.text(SUBTITLES[subtitle], x + 14 * unit, y, size);
        }
    }
}
