package org.poping520.ogplay.game;

import android.app.Activity;
import android.app.Presentation;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.ColorDrawable;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.Looper;
import android.view.View;
import android.view.WindowManager;
import android.webkit.WebView;
import java.nio.ByteBuffer;
import java.util.function.LongSupplier;

/** Replaceable, UI-thread capture carrier. It owns no physical-display window. */
final class WebContentCapture implements AutoCloseable {
    interface FrameSink {
        void frame(int width, int height, ByteBuffer bytes, int offset, int rowStride, int pixelStride);
    }
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final LongSupplier clockMillis;
    private final FrameSink sink;
    private final VirtualDisplay display;
    private final Presentation presentation;
    private ImageReader reader;
    private Image pending;
    private boolean visible = true, queued, closed;
    private long nextFrame;
    private int width, height;
    private static final long FRAME_MILLIS = 34; // At most 30 snapshots/second.
    private final Runnable capture = this::captureFrame;
    private void captureFrame() {
        queued = false;
        Image image = pending;
        pending = null;
        if (image == null) return;
        try {
            if (closed || !visible) return;
            Image.Plane plane = image.getPlanes()[0];
            ByteBuffer data = plane.getBuffer();
            sink.frame(image.getWidth(), image.getHeight(), data, data.position(), plane.getRowStride(), plane.getPixelStride());
            nextFrame = clockMillis.getAsLong() + FRAME_MILLIS;
        } finally { image.close(); }
    }

    WebContentCapture(Activity activity, LongSupplier clockMillis, FrameSink sink) {
        this.clockMillis = clockMillis;
        this.sink = sink;
        width = height = 1;
        reader = makeReader(width, height);
        DisplayManager manager = (DisplayManager)activity.getSystemService(Activity.DISPLAY_SERVICE);
        display = manager.createVirtualDisplay("OGPlay guest WebView", width, height, 160, reader.getSurface(),
            DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY | DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION);
        if (display == null) {
            reader.close();
            throw new IllegalStateException("Offscreen WebView display unavailable");
        }
        presentation = new Presentation(activity, display.getDisplay());
        presentation.getWindow().addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED);
        presentation.getWindow().setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
    }

    private ImageReader makeReader(int w, int h) {
        ImageReader result = ImageReader.newInstance(w, h, PixelFormat.RGBA_8888, 3);
        result.setOnImageAvailableListener(current -> {
            try {
                Image image = current.acquireLatestImage();
                if (image == null) return;
                if (closed || !visible || current != reader) { image.close(); return; }
                if (pending != null) pending.close();
                pending = image;
                if (!queued) {
                    queued = true;
                    ui.postDelayed(capture, Math.max(0, nextFrame - clockMillis.getAsLong()));
                }
            } catch (IllegalStateException error) {
                if (!closed && current == reader) throw error;
            }
        }, ui);
        return result;
    }

    android.content.Context context() { return presentation.getContext(); }
    void attach(WebView web) { presentation.setContentView(web); presentation.show(); }

    void configure(int w, int h, float density, boolean shown) {
        if (closed) return;
        if (w < 1 || h < 1 || w > 8192 || h > 8192 || (long)w * h > 16 * 1024 * 1024 || !Float.isFinite(density) || density <= 0)
            throw new IllegalArgumentException("Invalid WebView viewport");
        // A density-only change (including the initial 1x1 placeholder) can block
        // WindowManager transitions on Android 15. Apply it with the next size change.
        if (width != w || height != h) {
            discardPending();
            ImageReader old = reader;
            reader = makeReader(w, h);
            width = w; height = h;
            display.resize(w, h, Math.max(1, Math.round(160 * density)));
            display.setSurface(reader.getSurface());
            old.close();
        }
        visible = shown;
        presentation.getWindow().getDecorView().setVisibility(shown ? View.VISIBLE : View.INVISIBLE);
        if (!shown) discardPending();
    }

    private void discardPending() {
        ui.removeCallbacks(capture);
        queued = false;
        if (pending != null) { pending.close(); pending = null; }
    }

    @Override public void close() {
        if (closed) return;
        closed = true;
        discardPending();
        presentation.dismiss();
        display.release();
        reader.close();
    }
}
