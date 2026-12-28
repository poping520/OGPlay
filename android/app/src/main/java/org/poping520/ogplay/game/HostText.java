package org.poping520.ogplay.game;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.text.TextPaint;

import java.nio.ByteBuffer;
import java.util.Locale;

/** Text in the face of OGPlay's own pictures over a game: the close dialog and the key hints. */
final class HostText {
    private HostText() {
    }

    /** The launcher's Latin face (staged with the runtime data); other scripts come from the system's fonts. */
    static Typeface typeface(Context context, int weight) {
        Typeface face = new Typeface.Builder(context.getAssets(), "data/fonts/sn-pro-wght.ttf")
                .setFontVariationSettings("'wght' " + weight)
                .setWeight(weight)
                .setFallback("sans-serif")
                .build();
        return face != null ? face : Typeface.create(Typeface.SANS_SERIF, weight, false);
    }

    static TextPaint paint(Context context, float pixels, int weight, String language) {
        TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        paint.setTypeface(typeface(context, weight));
        paint.setTextSize(pixels);
        paint.setTextLocale(Locale.forLanguageTag(language)); // picks the CJK glyph forms
        return paint;
    }

    /** One line as coverage: {width, height, origin, baseline, advance as float bits} and the rows (hal/host_text.h). */
    static Object[] mask(Context context, String text, float pixels, int weight, String language) {
        TextPaint paint = paint(context, pixels, weight, language);
        Paint.FontMetrics metrics = paint.getFontMetrics();
        float advance = paint.measureText(text);
        int padding = (int) Math.ceil(pixels * 0.15f) + 1;
        int baseline = (int) Math.ceil(-metrics.top) + padding;
        int width = (int) Math.ceil(advance) + 2 * padding;
        int height = baseline + (int) Math.ceil(metrics.bottom) + padding;
        Bitmap bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ALPHA_8);
        new Canvas(bitmap).drawText(text, padding, baseline, paint);
        byte[] rows = new byte[bitmap.getByteCount()];
        bitmap.copyPixelsToBuffer(ByteBuffer.wrap(rows));
        int stride = bitmap.getRowBytes();
        byte[] coverage = new byte[width * height];
        for (int row = 0; row < height; ++row) System.arraycopy(rows, row * stride, coverage, row * width, width);
        bitmap.recycle();
        return new Object[]{new int[]{width, height, padding, baseline, Float.floatToRawIntBits(advance)}, coverage};
    }
}
