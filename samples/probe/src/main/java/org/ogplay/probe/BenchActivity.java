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
 * Probe 3D: a cinematic rain-soaked megacity that loops every 1800 frames with a fixed workload, used
 * as OGPlay's 3D performance baseline. Outside the probe test-ID/baseline protocol. Java runs the
 * GLSurfaceView loop, the drone swarm, statistics and the HUD; libogbench runs Lua game scripts, the
 * native simulation on its own thread, OpenSL audio and the GL passes.
 */
public final class BenchActivity extends Activity {
    private GLSurfaceView view;

    static Intent previewIntent(Activity activity, JSONObject config) throws JSONException {
        Intent intent = new Intent(activity, BenchActivity.class);
        intent.putExtra("hud", config.optString("hud", "compact"));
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
        final Scene scene = new Scene(view, getAssets(), getIntent().getStringExtra("hud"), frame);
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
        private static final String[] SHOTS = {"Descent", "Skyway", "Plaza", "Close-up", "Chase", "Spire", "Blast",
            "Reveal"};
        private static final String[] SUBTITLES = {"", "VANTA BAY  02:47  RAIN 14 MM/H", "SKYWAY 9  OUTBOUND",
            "LOWER PLAZA  NIGHT MARKET", "THE COURIER", "CANYON RUN", "SPIRE OF VANTA", "SKYWAY 9  INCIDENT",
            "OGPLAY  PROBE 3D"};
        private static final String[] STAGES = {"Lua", "Sim", "Anim", "Particles", "Cull", "Wait", "Upload",
            "Shadow", "Reflect", "Main", "Post", "Java"};
        private static final int[] STAGE_COLORS = {0xff7de07d, 0xff6ab0ff, 0xffc58aff, 0xffffb35a, 0xffffe066,
            0xff8a8a8a, 0xff4fd6c8, 0xffe06a9a, 0xff7a9aff, 0xffff6a6a, 0xffb0e0ff, 0xfff0a0ff};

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

        Scene(GLSurfaceView view, AssetManager assets, String hudMode, int target) {
            this.view = view;
            this.assets = assets;
            this.hudMode = hudMode;
            this.target = target;
        }

        @Override public void onSurfaceCreated(GL10 unused, EGLConfig config) {
            hud.create();
            int ads = BenchHud.upload(BenchHud.adsAtlas(), false);
            error = BenchNative.init(assets, ads);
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
            float[] values = {stats[BenchNative.LUA], stats[BenchNative.SIM], stats[BenchNative.ANIM],
                stats[BenchNative.PARTICLES], stats[BenchNative.CULL], stats[BenchNative.WAIT],
                stats[BenchNative.UPLOAD], stats[BenchNative.SHADOW], stats[BenchNative.REFLECT],
                stats[BenchNative.MAIN], stats[BenchNative.POST], javaMs};
            for (int i = 0; i < stageMs.length; i++) stageMs[i] = stageMs[i] * 0.9f + values[i] * 0.1f;
            if (now - lastLog >= LOG_NS) {
                lastLog = now;
                Log.i(TAG, String.format(Locale.US,
                        "{\"schema\":\"ogplay.bench/2\",\"kind\":\"second\",\"workload\":%d,\"frame\":%d,\"pass\":%d,"
                                + "\"shot\":%d,\"fps\":%.2f,\"frame_ms\":%.2f,\"worst_ms\":%.2f,\"lua_ms\":%.2f,"
                                + "\"sim_ms\":%.2f,\"anim_ms\":%.2f,\"particles_ms\":%.2f,\"cull_ms\":%.2f,"
                                + "\"wait_ms\":%.2f,\"gl_ms\":%.2f,\"java_ms\":%.2f,\"draws\":%d,\"gl_calls\":%d,"
                                + "\"triangles\":%d,\"upload_kb\":%d,\"lua_kb\":%d,\"particles\":%d,"
                                + "\"audio_underruns\":%d,\"width\":%d,\"height\":%d}",
                        BenchNative.WORKLOAD_VERSION, frame, pass, shot + 1, fps, frameMs, worstMs, values[0],
                        values[1], values[2], values[3], values[4], values[5],
                        values[6] + values[7] + values[8] + values[9] + values[10], javaMs,
                        (int) stats[BenchNative.DRAWS], (int) stats[BenchNative.GL_CALLS],
                        (int) stats[BenchNative.TRIANGLES], (int) stats[BenchNative.UPLOAD_BYTES] / 1024,
                        (int) stats[BenchNative.LUA_KB], (int) stats[BenchNative.PARTICLE_COUNT],
                        (int) stats[BenchNative.UNDERRUNS], width, height));
            }
        }

        /** Closes a 1800-frame pass; pass 1 includes start-up and JIT warm-up and is reported as warm-up. */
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
                        "{\"schema\":\"ogplay.bench/2\",\"kind\":\"pass\",\"workload\":%d,\"pass\":%d,\"warmup\":%b,"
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

        /** Heading-up radar of traffic and pedestrians around the camera, 450 m across. */
        private void drawMinimap(BenchHud h, float unit, float bar) {
            float radius = 62 * unit;
            float cx = width - radius - 24 * unit, cy = bar + radius + 18 * unit;
            h.setColor(0, 0, 0, 0.5f);
            h.rect(cx - radius, cy - radius, radius * 2, radius * 2);
            h.setColor(0.3f, 1, 0.9f, 0.35f);
            h.rect(cx - radius, cy, radius * 2, unit);
            h.rect(cx, cy - radius, unit, radius * 2);
            float camX = map[0], camZ = map[1], yaw = map[2];
            float cos = (float) Math.cos(yaw), sin = (float) Math.sin(yaw), scale = radius / 225f;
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
            float bar = stats[BenchNative.LETTERBOX] * height;
            float x = 22 * unit, y = bar + 18 * unit;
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
                if ((int)stats[BenchNative.SHOT] == 4) drawTargets(h, unit, bar);
                drawMinimap(h, unit, bar);
                drawSubtitle(h, unit, bar);
            } else {
                // Put the single status line inside the matte whenever the aspect ratio allows it.
                float top = Math.max(12 * unit, (bar - 28 * unit) * 0.5f);
                float size = 18 * unit;
                if (bar < 52 * unit) {
                    h.setColor(0.01f, 0.025f, 0.06f, 0.76f);
                    h.rect(x, top, h.measure(rate, size) + h.measure(scoreText, size) + 44 * unit, 28 * unit);
                }
                h.setColor(0.2f, 0.91f, 0.97f, 1);
                h.rect(x, top + 6 * unit, 3 * unit, 16 * unit);
                h.setColor(0.92f, 0.96f, 1, 1);
                float end = h.text(rate, x + 12 * unit, top + 20 * unit, size);
                h.setColor(1, 0.78f, 0.42f, 1);
                h.text(scoreText, end + 18 * unit, top + 20 * unit, size);
            }
            float title = stats[BenchNative.TITLE];
            if (title < 0) {
                h.setColor(1, 0.4f, 0.4f, 1);
                h.text("Lua script error, see log", x, height - bar - 30 * unit, 20 * unit);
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
            h.rect(x - 10 * unit, y, 430 * unit, 330 * unit);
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
            h.text(String.format(Locale.US, "lua %dkB  particles %d  cars %d",
                    (int) stats[BenchNative.LUA_KB], (int) stats[BenchNative.PARTICLE_COUNT],
                    (int) stats[BenchNative.VEHICLES]), x, y + 114 * unit, 17 * unit);
            // Stage bars, scaled to 33 ms.
            float by = y + 132 * unit;
            for (int i = 0; i < STAGES.length; i++) {
                float row = by + (i % 6) * 22 * unit;
                float col = x + (i / 6) * 205 * unit;
                int c = STAGE_COLORS[i];
                h.setColor(((c >> 16) & 255) / 255f, ((c >> 8) & 255) / 255f, (c & 255) / 255f, 0.9f);
                h.rect(col + 74 * unit, row + 4 * unit, Math.min(stageMs[i] / 33f, 1f) * 80 * unit, 12 * unit);
                h.setColor(0.9f, 0.9f, 0.95f, 1);
                h.text(STAGES[i], col, row + 16 * unit, 14 * unit);
                h.text(String.format(Locale.US, "%.1f", stageMs[i]), col + 158 * unit, row + 16 * unit, 14 * unit);
            }
            // Per-shot FPS of the last pass.
            float sy = by + 138 * unit;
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

        private void drawTargets(BenchHud h, float unit, float bar) {
            // Target brackets.
            int targets = (int) stats[BenchNative.TARGETS];
            for (int i = 0; i < targets; i++) {
                int o = BenchNative.TARGET_DATA + i * 4;
                float tx = stats[o] * width, ty = stats[o + 1] * height, distance = stats[o + 2];
                int id = (int) stats[o + 3];
                if (id > 2 || ty < bar + 10 || ty > height - bar - 10) continue;
                float s = Math.max(10 * unit, Math.min(40 * unit, 900 * unit / Math.max(distance, 1)));
                if (id == 1) h.setColor(1, 0.8f, 0.2f, 0.9f);
                else
                    h.setColor(0.4f, 0.6f, 1, 0.9f);
                float t = 2 * unit;
                h.rect(tx - s, ty - s, s * 0.5f, t);
                h.rect(tx - s, ty - s, t, s * 0.5f);
                h.rect(tx + s * 0.5f, ty - s, s * 0.5f, t);
                h.rect(tx + s - t, ty - s, t, s * 0.5f);
                h.rect(tx - s, ty + s - t, s * 0.5f, t);
                h.rect(tx - s, ty + s * 0.5f, t, s * 0.5f);
                h.rect(tx + s * 0.5f, ty + s - t, s * 0.5f, t);
                h.rect(tx + s - t, ty + s * 0.5f, t, s * 0.5f);
                String label = id == 1 ? "COURIER" : "PD-07";
                h.text(String.format(Locale.US, "%s %dm", label, (int) distance), tx + s + 4 * unit, ty - s + 12 * unit,
                        12 * unit);
            }
        }

        private void drawSubtitle(BenchHud h, float unit, float bar) {
            int subtitle = (int) stats[BenchNative.SUBTITLE];
            if (subtitle > 0 && subtitle < SUBTITLES.length && bar > 20 && subtitle != 8) {
                float size = Math.min(bar * 0.4f, 26 * unit);
                String text = SUBTITLES[subtitle];
                h.setColor(0.95f, 0.95f, 1, 0.85f * (1 - stats[BenchNative.FADE]));
                h.text(text, (width - h.measure(text, size)) * 0.5f, height - bar * 0.4f, size);
            }
        }
    }
}
