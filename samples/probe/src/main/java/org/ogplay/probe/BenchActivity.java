package org.ogplay.probe;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PorterDuff;
import android.graphics.RectF;
import android.opengl.GLES20;
import android.opengl.GLSurfaceView;
import android.opengl.GLUtils;
import android.os.Bundle;
import android.util.Log;
import android.view.WindowManager;
import java.util.Locale;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/**
 * Comprehensive 3D load scene for host performance work, deliberately outside the Probe
 * test-ID/baseline protocol. Java runs the camera, ship flocking and statistics; libogbench
 * does the native simulation and all scene drawing. Every frame does the same work.
 */
public final class BenchActivity extends Activity {
    private GLSurfaceView view;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        BenchNative.load();
        view = new GLSurfaceView(this);
        view.setEGLContextClientVersion(2);
        view.setEGLConfigChooser(8, 8, 8, 8, 16, 0);
        view.setRenderer(new Scene());
        setContentView(view);
    }

    @Override protected void onResume() {
        super.onResume();
        view.onResume();
    }

    @Override protected void onPause() {
        view.onPause();
        super.onPause();
    }

    private static final class Scene implements GLSurfaceView.Renderer {
        private static final String TAG = "OGBench";
        private static final int SHIPS = 132;
        private static final long WARMUP_NS = 3000000000L;
        private static final long WINDOW_NS = 500000000L;
        private static final long LOG_NS = 1000000000L;
        private static final int HUD_W = 560, HUD_H = 104;

        private final Ships ships = new Ships(SHIPS);
        private final float[] state = new float[8 + SHIPS * 6];
        private final Bitmap hud = Bitmap.createBitmap(HUD_W, HUD_H, Bitmap.Config.ARGB_8888);
        private final Canvas canvas = new Canvas(hud);
        private final Paint big = text(40), small = text(21), panel = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF panelRect = new RectF(0, 0, HUD_W, HUD_H);
        private final int[] textures = new int[1];
        private int frame, width, height;
        private boolean hudDirty;
        // Statistics: a 0.5 s window for the live value, and an average after warm-up.
        private long first = -1, last, windowStart, averageStart = -1, lastLog;
        private int windowFrames, averageFrames;
        private long windowWorst;
        private float fps, frameMs, worstMs, average = -1;

        Scene() { panel.setColor(Color.argb(150, 0, 0, 0)); }

        private static Paint text(float size) {
            Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
            paint.setColor(Color.WHITE);
            paint.setTextSize(size);
            paint.setShadowLayer(2, 1, 1, Color.BLACK);
            return paint;
        }

        @Override public void onSurfaceCreated(GL10 unused, EGLConfig config) {
            String error = BenchNative.init();
            if (error != null) {
                Log.e(TAG, error);
                throw new IllegalStateException(error);
            }
            GLES20.glGenTextures(1, textures, 0);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, textures[0]);
            GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_NEAREST);
            GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_NEAREST);
            GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
            GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
            hudDirty = true;
        }

        @Override public void onSurfaceChanged(GL10 unused, int w, int h) {
            width = w;
            height = h;
            BenchNative.resize(w, h);
            hudDirty = true;
        }

        @Override public void onDrawFrame(GL10 unused) {
            measure(System.nanoTime());
            ships.step(frame, state);
            if (hudDirty) uploadHud();
            BenchNative.frame(frame, state, SHIPS, textures[0], HUD_W, HUD_H);
            frame++;
        }

        private void measure(long now) {
            if (first < 0) {
                first = last = windowStart = lastLog = now;
                return;
            }
            long delta = now - last;
            last = now;
            windowFrames++;
            if (delta > windowWorst) windowWorst = delta;
            if (averageStart >= 0) {
                averageFrames++;
            } else if (now - first >= WARMUP_NS) {
                averageStart = now;
                averageFrames = 0;
            }
            long span = now - windowStart;
            if (span >= WINDOW_NS) {
                fps = windowFrames * 1e9f / span;
                frameMs = span / 1e6f / windowFrames;
                worstMs = windowWorst / 1e6f;
                if (averageStart >= 0 && now > averageStart) average = averageFrames * 1e9f / (now - averageStart);
                windowStart = now;
                windowFrames = 0;
                windowWorst = 0;
                hudDirty = true;
            }
            if (now - lastLog >= LOG_NS) {
                lastLog = now;
                Log.i(TAG, String.format(Locale.US,
                        "{\"frame\":%d,\"fps\":%.2f,\"avg_fps\":%.2f,\"frame_ms\":%.2f,\"worst_ms\":%.2f,"
                                + "\"width\":%d,\"height\":%d}",
                        frame, fps, average, frameMs, worstMs, width, height));
            }
        }

        private void uploadHud() {
            hudDirty = false;
            canvas.drawColor(0, PorterDuff.Mode.CLEAR);
            canvas.drawRoundRect(panelRect, 10, 10, panel);
            canvas.drawText(String.format(Locale.US, "FPS %.1f", fps), 14, 44, big);
            String averageText = average < 0 ? "warming up" : String.format(Locale.US, "%.1f", average);
            canvas.drawText(String.format(Locale.US, "avg %s   %.1f ms   worst %.1f ms", averageText, frameMs, worstMs),
                    14, 70, small);
            canvas.drawText(String.format(Locale.US, "frame %d   %dx%d   GLES 2.0", frame, width, height), 14, 94, small);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, textures[0]);
            GLUtils.texImage2D(GLES20.GL_TEXTURE_2D, 0, hud, 0);
        }
    }

    /** Deterministic flocking: each ship chases a point on its orbit and keeps apart from the others. */
    private static final class Ships {
        private static final float TAU = (float) (Math.PI * 2);
        private final int count;
        private final float[] px, py, pz, vx, vy, vz, ax, ay, az, ring, phase, speed, height;

        Ships(int count) {
            this.count = count;
            px = new float[count]; py = new float[count]; pz = new float[count];
            vx = new float[count]; vy = new float[count]; vz = new float[count];
            ax = new float[count]; ay = new float[count]; az = new float[count];
            ring = new float[count]; phase = new float[count]; speed = new float[count]; height = new float[count];
            int seed = 0x5eed;
            for (int i = 0; i < count; i++) {
                seed = seed * 1103515245 + 12345;
                float r = ((seed >>> 8) & 0xffff) / 65535f;
                seed = seed * 1103515245 + 12345;
                float h = ((seed >>> 8) & 0xffff) / 65535f;
                ring[i] = 9f + (i & 3) * 1.6f + r;
                phase[i] = i * TAU / count;
                speed[i] = (0.12f + 0.05f * h) * ((i & 1) == 0 ? 1 : -1);
                height[i] = (h - 0.5f) * 5f;
                px[i] = (float) Math.cos(phase[i]) * ring[i];
                py[i] = height[i];
                pz[i] = (float) Math.sin(phase[i]) * ring[i];
            }
        }

        void step(int frame, float[] out) {
            float time = frame / 60f;
            for (int i = 0; i < count; i++) {
                float angle = phase[i] + time * speed[i];
                float tx = (float) Math.cos(angle) * ring[i];
                float ty = height[i] + 0.8f * (float) Math.sin(time * 1.3f + phase[i] * 2);
                float tz = (float) Math.sin(angle) * ring[i];
                float x = (tx - px[i]) * 0.004f, y = (ty - py[i]) * 0.004f, z = (tz - pz[i]) * 0.004f;
                for (int j = 0; j < count; j++) {
                    if (j == i) continue;
                    float dx = px[i] - px[j], dy = py[i] - py[j], dz = pz[i] - pz[j];
                    float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < 2.25f && d2 > 1e-4f) {
                        float k = 0.002f / d2;
                        x += dx * k;
                        y += dy * k;
                        z += dz * k;
                    }
                }
                ax[i] = x;
                ay[i] = y;
                az[i] = z;
            }
            for (int i = 0; i < count; i++) {
                float nx = vx[i] * 0.96f + ax[i], ny = vy[i] * 0.96f + ay[i], nz = vz[i] * 0.96f + az[i];
                float v2 = nx * nx + ny * ny + nz * nz;
                if (v2 > 0.0625f) {
                    float k = 0.25f / (float) Math.sqrt(v2);
                    nx *= k;
                    ny *= k;
                    nz *= k;
                }
                vx[i] = nx; vy[i] = ny; vz[i] = nz;
                px[i] += nx; py[i] += ny; pz[i] += nz;
                int o = 8 + i * 6;
                out[o] = px[i]; out[o + 1] = py[i]; out[o + 2] = pz[i];
                out[o + 3] = nx; out[o + 4] = ny; out[o + 5] = nz;
            }
            float orbit = frame * TAU / 1800f;
            out[0] = (float) Math.cos(orbit) * 29f;
            out[1] = 10f + 2f * (float) Math.sin(orbit * 2);
            out[2] = (float) Math.sin(orbit) * 29f;
            out[3] = 0f;
            out[4] = -1.5f;
            out[5] = 0f;
        }
    }
}
