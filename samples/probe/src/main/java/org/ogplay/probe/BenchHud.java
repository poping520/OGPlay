package org.ogplay.probe;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.opengl.GLES20;
import android.opengl.GLUtils;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.nio.ShortBuffer;

/**
 * HUD drawn from Java through the GLES20 bindings, like a libGDX SpriteBatch: quads are assembled in
 * a float array each frame, streamed into a VBO and drawn with a shared index buffer. Text uses a
 * glyph atlas rendered once with Canvas.
 */
final class BenchHud {
    private static final int MAX_QUADS = 2048;
    private static final int FLOATS_PER_VERTEX = 5;  // x, y, u, v, packed colour
    private static final int CELL_W = 32, CELL_H = 40, COLUMNS = 16;
    private static final int ATLAS_W = 512, ATLAS_H = 256;

    private static final String VERTEX =
            "attribute vec2 a_pos;\n"
            + "attribute vec2 a_uv;\n"
            + "attribute vec4 a_color;\n"
            + "uniform vec2 u_screen;\n"
            + "varying vec2 v_uv;\n"
            + "varying vec4 v_color;\n"
            + "void main() {\n"
            + "  v_uv = a_uv;\n"
            + "  v_color = a_color;\n"
            + "  gl_Position = vec4(a_pos.x / u_screen.x * 2.0 - 1.0, 1.0 - a_pos.y / u_screen.y * 2.0, 0.0, 1.0);\n"
            + "}\n";
    private static final String FRAGMENT =
            "precision mediump float;\n"
            + "uniform sampler2D u_tex;\n"
            + "varying vec2 v_uv;\n"
            + "varying vec4 v_color;\n"
            + "void main() { gl_FragColor = v_color * texture2D(u_tex, v_uv).a; }\n";

    private final float[] vertices = new float[MAX_QUADS * 4 * FLOATS_PER_VERTEX];
    private final FloatBuffer buffer = ByteBuffer.allocateDirect(vertices.length * 4)
            .order(ByteOrder.nativeOrder()).asFloatBuffer();
    private final float[] advance = new float[128];
    private int quads, program, vbo, ibo, atlas, screenLocation;
    private float width, height;
    private float color;

    void create() {
        program = link(VERTEX, FRAGMENT);
        GLES20.glBindAttribLocation(program, 0, "a_pos");
        GLES20.glBindAttribLocation(program, 1, "a_uv");
        GLES20.glBindAttribLocation(program, 2, "a_color");
        GLES20.glLinkProgram(program);
        screenLocation = GLES20.glGetUniformLocation(program, "u_screen");
        int[] ids = new int[2];
        GLES20.glGenBuffers(2, ids, 0);
        vbo = ids[0];
        ibo = ids[1];
        ShortBuffer indices = ByteBuffer.allocateDirect(MAX_QUADS * 6 * 2).order(ByteOrder.nativeOrder()).asShortBuffer();
        for (int q = 0; q < MAX_QUADS; q++) {
            short b = (short) (q * 4);
            indices.put(b).put((short) (b + 1)).put((short) (b + 2)).put(b).put((short) (b + 2)).put((short) (b + 3));
        }
        indices.position(0);
        GLES20.glBindBuffer(GLES20.GL_ELEMENT_ARRAY_BUFFER, ibo);
        GLES20.glBufferData(GLES20.GL_ELEMENT_ARRAY_BUFFER, MAX_QUADS * 12, indices, GLES20.GL_STATIC_DRAW);
        GLES20.glBindBuffer(GLES20.GL_ARRAY_BUFFER, vbo);
        GLES20.glBufferData(GLES20.GL_ARRAY_BUFFER, vertices.length * 4, null, GLES20.GL_STREAM_DRAW);
        atlas = upload(glyphAtlas(), false);
    }

    private static int link(String vertex, String fragment) {
        int program = GLES20.glCreateProgram();
        GLES20.glAttachShader(program, compile(GLES20.GL_VERTEX_SHADER, vertex));
        GLES20.glAttachShader(program, compile(GLES20.GL_FRAGMENT_SHADER, fragment));
        return program;
    }

    private static int compile(int type, String source) {
        int shader = GLES20.glCreateShader(type);
        GLES20.glShaderSource(shader, source);
        GLES20.glCompileShader(shader);
        return shader;
    }

    static int upload(Bitmap bitmap, boolean repeat) {
        int[] ids = new int[1];
        GLES20.glGenTextures(1, ids, 0);
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, ids[0]);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
        int wrap = repeat ? GLES20.GL_REPEAT : GLES20.GL_CLAMP_TO_EDGE;
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, wrap);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, wrap);
        GLUtils.texImage2D(GLES20.GL_TEXTURE_2D, 0, bitmap, 0);
        bitmap.recycle();
        return ids[0];
    }

    private Bitmap glyphAtlas() {
        Bitmap bitmap = Bitmap.createBitmap(ATLAS_W, ATLAS_H, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bitmap);
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(Color.WHITE);
        paint.setTypeface(Typeface.create(Typeface.MONOSPACE, Typeface.BOLD));
        paint.setTextSize(30);
        for (int c = 32; c < 127; c++) {
            int cell = c - 32;
            float x = (cell % COLUMNS) * CELL_W, y = (cell / COLUMNS) * CELL_H;
            canvas.drawText(String.valueOf((char) c), x + 2, y + 31, paint);
            advance[c] = paint.measureText(String.valueOf((char) c));
        }
        // Solid cell for rectangles: the last cell of the atlas.
        Paint solid = new Paint();
        solid.setColor(Color.WHITE);
        canvas.drawRect(ATLAS_W - CELL_W + 4, ATLAS_H - CELL_H + 4, ATLAS_W - 4, ATLAS_H - 4, solid);
        return bitmap;
    }

    /** Eight fictional advertisements, 256x256 each, for the hologram atlas. */
    static Bitmap adsAtlas() {
        Bitmap bitmap = Bitmap.createBitmap(1024, 512, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bitmap);
        String[][] ads = {{"NOODLE", "24H", "#ff2a9a", "#2a0a40"}, {"VOLT 7", "ENERGY", "#20e8ff", "#041a30"},
            {"SYNTH", "OPTICS", "#ffb020", "#301000"}, {"KAIJU", "CAFE", "#7dff6a", "#062010"},
            {"AERO", "TAXI", "#ffd84a", "#201608"}, {"BLUE", "LOTUS", "#5aa0ff", "#060c2a"},
            {"NEURAL", "INK", "#ff4a4a", "#200608"}, {"ORBIT", "LINE", "#c070ff", "#14062a"}};
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        Typeface face = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD);
        for (int i = 0; i < ads.length; i++) {
            float x = (i % 4) * 256, y = (i / 4) * 256;
            int fg = Color.parseColor(ads[i][2]), bg = Color.parseColor(ads[i][3]);
            paint.setShader(new LinearGradient(x, y, x, y + 256, bg, Color.BLACK, Shader.TileMode.CLAMP));
            canvas.drawRect(x, y, x + 256, y + 256, paint);
            paint.setShader(new RadialGradient(x + 128, y + 96, 90, fg, Color.TRANSPARENT, Shader.TileMode.CLAMP));
            paint.setAlpha(140);
            canvas.drawCircle(x + 128, y + 96, 90, paint);
            paint.setShader(null);
            paint.setAlpha(255);
            paint.setColor(fg);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(6);
            canvas.drawCircle(x + 128, y + 96, 52 + (i % 3) * 8, paint);
            canvas.drawRect(x + 10, y + 10, x + 246, y + 246, paint);
            paint.setStyle(Paint.Style.FILL);
            paint.setTypeface(face);
            paint.setTextAlign(Paint.Align.CENTER);
            paint.setTextSize(44);
            canvas.drawText(ads[i][0], x + 128, y + 196, paint);
            paint.setTextSize(26);
            paint.setColor(Color.WHITE);
            canvas.drawText(ads[i][1], x + 128, y + 232, paint);
            for (int k = 0; k < 6; k++) {
                paint.setColor(fg);
                paint.setAlpha(60 + 30 * k);
                canvas.drawRect(x + 30 + k * 34, y + 150, x + 54 + k * 34, y + 158, paint);
            }
            paint.setAlpha(255);
        }
        return bitmap;
    }

    void begin(int w, int h) {
        width = w;
        height = h;
        quads = 0;
        setColor(1, 1, 1, 1);
    }

    /** Colours are premultiplied here, matching the ONE, ONE_MINUS_SRC_ALPHA blend. */
    void setColor(float r, float g, float b, float a) {
        r *= a;
        g *= a;
        b *= a;
        int packed = ((int) (a * 255) << 24) | ((int) (b * 255) << 16) | ((int) (g * 255) << 8) | (int) (r * 255);
        color = Float.intBitsToFloat(packed & 0xfeffffff);
    }

    private void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
        if (quads >= MAX_QUADS) return;
        int o = quads * 4 * FLOATS_PER_VERTEX;
        float[] v = vertices;
        v[o] = x0; v[o + 1] = y0; v[o + 2] = u0; v[o + 3] = v0; v[o + 4] = color;
        v[o + 5] = x1; v[o + 6] = y0; v[o + 7] = u1; v[o + 8] = v0; v[o + 9] = color;
        v[o + 10] = x1; v[o + 11] = y1; v[o + 12] = u1; v[o + 13] = v1; v[o + 14] = color;
        v[o + 15] = x0; v[o + 16] = y1; v[o + 17] = u0; v[o + 18] = v1; v[o + 19] = color;
        quads++;
    }

    void rect(float x, float y, float w, float h) {
        float u0 = (ATLAS_W - CELL_W + 10) / (float) ATLAS_W, v0 = (ATLAS_H - CELL_H + 10) / (float) ATLAS_H;
        float u1 = (ATLAS_W - 10) / (float) ATLAS_W, v1 = (ATLAS_H - 10) / (float) ATLAS_H;
        quad(x, y, x + w, y + h, u0, v0, u1, v1);
    }

    /** Draws text with its baseline at y; size is the glyph height in pixels. */
    float text(String s, float x, float y, float size) {
        float scale = size / 30f;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < 32 || c >= 127) c = '?';
            int cell = c - 32;
            float cx = (cell % COLUMNS) * CELL_W, cy = (cell / COLUMNS) * CELL_H;
            if (c != ' ') {
                quad(x, y - 31 * scale, x + CELL_W * scale, y + 9 * scale, cx / ATLAS_W, cy / ATLAS_H,
                        (cx + CELL_W) / ATLAS_W, (cy + CELL_H) / ATLAS_H);
            }
            x += advance[c] * scale;
        }
        return x;
    }

    float measure(String s, float size) {
        float w = 0;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            w += advance[c < 32 || c >= 127 ? '?' : c];
        }
        return w * size / 30f;
    }

    void end() {
        if (quads == 0) return;
        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0);
        GLES20.glViewport(0, 0, (int) width, (int) height);
        GLES20.glDisable(GLES20.GL_DEPTH_TEST);
        GLES20.glDisable(GLES20.GL_CULL_FACE);
        GLES20.glEnable(GLES20.GL_BLEND);
        GLES20.glBlendFunc(GLES20.GL_ONE, GLES20.GL_ONE_MINUS_SRC_ALPHA);
        GLES20.glUseProgram(program);
        GLES20.glUniform2f(screenLocation, width, height);
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, atlas);
        buffer.position(0);
        buffer.put(vertices, 0, quads * 4 * FLOATS_PER_VERTEX);
        buffer.position(0);
        GLES20.glBindBuffer(GLES20.GL_ARRAY_BUFFER, vbo);
        GLES20.glBufferSubData(GLES20.GL_ARRAY_BUFFER, 0, quads * 4 * FLOATS_PER_VERTEX * 4, buffer);
        GLES20.glBindBuffer(GLES20.GL_ELEMENT_ARRAY_BUFFER, ibo);
        GLES20.glEnableVertexAttribArray(0);
        GLES20.glEnableVertexAttribArray(1);
        GLES20.glEnableVertexAttribArray(2);
        GLES20.glVertexAttribPointer(0, 2, GLES20.GL_FLOAT, false, 20, 0);
        GLES20.glVertexAttribPointer(1, 2, GLES20.GL_FLOAT, false, 20, 8);
        GLES20.glVertexAttribPointer(2, 4, GLES20.GL_UNSIGNED_BYTE, true, 20, 16);
        GLES20.glDrawElements(GLES20.GL_TRIANGLES, quads * 6, GLES20.GL_UNSIGNED_SHORT, 0);
        GLES20.glDisableVertexAttribArray(0);
        GLES20.glDisableVertexAttribArray(1);
        GLES20.glDisableVertexAttribArray(2);
        GLES20.glDisable(GLES20.GL_BLEND);
        quads = 0;
    }
}
