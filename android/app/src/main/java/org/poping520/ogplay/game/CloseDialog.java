package org.poping520.ogplay.game;

import android.animation.TimeInterpolator;
import android.app.Activity;
import android.app.Dialog;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.os.Build;
import android.os.Bundle;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.text.TextUtils;
import android.view.DisplayCutout;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewOutlineProvider;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.animation.PathInterpolator;
import android.widget.Button;

import java.util.Locale;

/**
 * The close confirmation in the launcher's look over the dimmed game: a night-blue card lit by the game icon's colour,
 * with the launcher's pill buttons. The palette is src/hal/close_dialog_style.h; lengths are dp. The back key and a tap
 * outside the card answer cancel.
 */
final class CloseDialog extends Dialog {
    static final int CANCEL = 0;
    static final int CONFIRM = 1;
    static final int LIBRARY = 2;

    /** What the dialog shows; icon may be null, and an empty library label leaves that choice out. */
    static final class Content {
        String title;
        String game;
        String message;
        String confirm;
        String cancel;
        String library;
        String language;
        Bitmap icon;
        int glow;
    }

    private static final int SCRIM = 0x94090c16;
    private static final int CARD_TOP = 0xff1a2136;
    private static final int CARD_BOTTOM = 0xff121726;
    private static final int EDGE = 0x1fffffff;
    private static final int GLASS = 0x17ffffff;
    private static final int GLASS_LIT = 0x38ffffff;
    private static final int INK = 0xfff2f4fa;
    private static final int SOFT = 0xffc4cadb;
    private static final int MUTED = 0xff9ea6bb;
    private static final int YELLOW = 0xffffc21a;
    private static final int YELLOW_LIT = 0xffffd04d;
    private static final int YELLOW_INK = 0xff2a2000;
    private static final int DANGER = 0xffff5a52;
    private static final int DANGER_INK = 0xff2b0705;
    private static final int KEY = 0xfff6e9d2;
    private static final int KEY_INK = 0xff3a2f22;

    private static final float CARD_WIDTH = 404;
    private static final float MIN_CARD_WIDTH = 300;
    private static final float WINDOW_MARGIN = 16;
    private static final float PADDING = 24;
    private static final float CARD_RADIUS = 24;
    private static final float ICON_SIZE = 80; // the running icon carries its own transparent margin
    private static final float ICON_INSET = 8; // that margin, taken back so the plate lines up with the text
    private static final float HEADER = ICON_SIZE - ICON_INSET * 2;
    private static final float HEADER_GAP = 18;
    private static final float PILLS_TOP = 24;
    private static final float PILL_HEIGHT = 50;
    private static final float PILL_GAP = 12;
    private static final float KEY_SIZE = 32;
    private static final float KEY_INSET = 9;
    private static final float KEY_GAP = 8;
    private static final float LABEL_INSET = 14;
    private static final float RING = 5; // room for the focus ring around a pill

    private final Content content;
    private final View host;
    private final float density;
    private final float textScale;
    private int answer = CANCEL;

    CloseDialog(Activity activity, Content content) {
        super(activity, android.R.style.Theme_Translucent_NoTitleBar);
        this.content = content;
        host = activity.getWindow().getDecorView();
        density = activity.getResources().getDisplayMetrics().density;
        textScale = Math.max(1f, Math.min(1.3f, activity.getResources().getConfiguration().fontScale));
    }

    int answer() {
        return answer;
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        Window window = getWindow();
        window.setTitle(content.title);
        window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        window.setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
        window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        window.addFlags(WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN);
        window.setWindowAnimations(0);
        WindowManager.LayoutParams attributes = window.getAttributes();
        attributes.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        window.setAttributes(attributes);

        Stage stage = new Stage(getContext());
        setContentView(stage);
        stage.setAlpha(0);
        stage.animate().alpha(1).setDuration(180);
        TimeInterpolator rise = new PathInterpolator(.2f, .8f, .2f, 1f);
        stage.card.setTranslationY(14 * density);
        stage.card.animate().translationY(0).setDuration(260).setInterpolator(rise);
    }

    /** Shows without the system bars appearing: a focusable window brings them back over a fullscreen game. */
    @Override
    public void show() {
        Window window = getWindow();
        window.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
        super.show();
        window.getDecorView().setSystemUiVisibility(host.getSystemUiVisibility());
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false);
            WindowInsets insets = host.getRootWindowInsets();
            WindowInsetsController bars = window.getInsetsController();
            if (bars != null && insets != null && !insets.isVisible(WindowInsets.Type.statusBars())) {
                bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                bars.hide(WindowInsets.Type.systemBars());
            }
        }
        window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
    }

    private void choose(int value) {
        answer = value;
        dismiss();
    }

    private TextPaint paint(float size, int weight, int color) {
        TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        paint.setTypeface(typeface(weight));
        paint.setTextSize(size * textScale);
        paint.setColor(color);
        paint.setTextLocale(Locale.forLanguageTag(content.language)); // picks the CJK glyph forms
        return paint;
    }

    // The launcher's Latin face (staged with the runtime data); other scripts come from the system's fonts.
    private Typeface typeface(int weight) {
        Typeface face = new Typeface.Builder(getContext().getAssets(), "data/fonts/sn-pro-wght.ttf")
                .setFontVariationSettings("'wght' " + weight)
                .setWeight(weight)
                .setFallback("sans-serif")
                .build();
        return face != null ? face : Typeface.create(Typeface.SANS_SERIF, weight, false);
    }

    private static float height(TextPaint paint) {
        return paint.descent() - paint.ascent();
    }

    private static void line(Canvas canvas, String text, float left, float top, float width, TextPaint paint) {
        CharSequence shown = TextUtils.ellipsize(text, paint, width, TextUtils.TruncateAt.END);
        canvas.drawText(shown, 0, shown.length(), left, top - paint.ascent(), paint);
    }

    private static int alpha(int color, float alpha) {
        return Math.round(alpha * 255) << 24 | color & 0xffffff;
    }

    /** The scrim, with the card centred clear of display cutouts and shrunk where the screen is too small for it. */
    private final class Stage extends ViewGroup {
        private final Card card;
        private int cutLeft;
        private int cutTop;
        private int cutRight;
        private int cutBottom;

        Stage(Context context) {
            super(context);
            setBackgroundColor(SCRIM);
            setClipChildren(false);
            card = new Card(context);
            addView(card);
            setOnClickListener(view -> choose(CANCEL));
            setFocusable(false);
            setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        @Override
        public WindowInsets onApplyWindowInsets(WindowInsets insets) {
            DisplayCutout cutout = insets.getDisplayCutout();
            cutLeft = cutout != null ? cutout.getSafeInsetLeft() : 0;
            cutTop = cutout != null ? cutout.getSafeInsetTop() : 0;
            cutRight = cutout != null ? cutout.getSafeInsetRight() : 0;
            cutBottom = cutout != null ? cutout.getSafeInsetBottom() : 0;
            requestLayout();
            return insets;
        }

        private float room(int size, int before, int after) {
            return size - before - after - WINDOW_MARGIN * 2 * density;
        }

        @Override
        protected void onMeasure(int widthSpec, int heightSpec) {
            int width = MeasureSpec.getSize(widthSpec);
            setMeasuredDimension(width, MeasureSpec.getSize(heightSpec));
            float wanted = Math.max(MIN_CARD_WIDTH, Math.min(CARD_WIDTH, room(width, cutLeft, cutRight) / density));
            card.measure(MeasureSpec.makeMeasureSpec(Math.round(wanted * density), MeasureSpec.EXACTLY),
                    MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED));
        }

        @Override
        protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
            int width = card.getMeasuredWidth();
            int height = card.getMeasuredHeight();
            int x = (cutLeft + right - left - cutRight - width) / 2;
            int y = (cutTop + bottom - top - cutBottom - height) / 2;
            card.layout(x, y, x + width, y + height);
            float scale = Math.min(room(right - left, cutLeft, cutRight) / width,
                    room(bottom - top, cutTop, cutBottom) / height);
            scale = Math.max(.4f, Math.min(1f, scale));
            card.setScaleX(scale);
            card.setScaleY(scale);
        }
    }

    private final class Card extends ViewGroup {
        private final TextPaint title = paint(21, 800, INK);
        private final TextPaint game = paint(14, 700, MUTED);
        private final TextPaint message = paint(15, 600, SOFT);
        private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final Pill cancel;
        private final Pill confirm;
        private final Pill library;
        private StaticLayout lines;
        private Shader night;
        private Shader glow;

        Card(Context context) {
            super(context);
            setWillNotDraw(false);
            setClickable(true); // a tap on the card is not one outside it
            setFocusable(false);
            setContentDescription(content.title + "\n" + content.game + "\n" + content.message);
            setElevation(20 * density);
            setOutlineProvider(new ViewOutlineProvider() {
                @Override
                public void getOutline(View view, Outline outline) {
                    outline.setRoundRect(0, 0, view.getWidth(), view.getHeight(), CARD_RADIUS * density);
                }
            });
            library = content.library.isEmpty() ? null : new Pill(context, content.library, LIBRARY);
            cancel = new Pill(context, content.cancel, CANCEL);
            confirm = new Pill(context, content.confirm, CONFIRM);
            cancel.setFocusedByDefault(true); // Enter keeps the game running
            if (library != null) addView(library);
            addView(cancel);
            addView(confirm);
        }

        private float pillsHeight() {
            return library != null ? PILL_HEIGHT * 2 + PILL_GAP : PILL_HEIGHT;
        }

        private float half(float width) {
            return (width - PADDING * 2 - PILL_GAP) / 2;
        }

        private void measurePill(View pill, float width) {
            pill.measure(MeasureSpec.makeMeasureSpec(Math.round((width + RING * 2) * density), MeasureSpec.EXACTLY),
                    MeasureSpec.makeMeasureSpec(Math.round((PILL_HEIGHT + RING * 2) * density), MeasureSpec.EXACTLY));
        }

        private void place(View pill, float left, float top) {
            int x = Math.round((left - RING) * density);
            int y = Math.round((top - RING) * density);
            pill.layout(x, y, x + pill.getMeasuredWidth(), y + pill.getMeasuredHeight());
        }

        @Override
        protected void onMeasure(int widthSpec, int heightSpec) {
            float width = MeasureSpec.getSize(widthSpec) / density;
            int line = Math.round(23 * textScale);
            lines = StaticLayout.Builder.obtain(content.message, 0, content.message.length(), message,
                            (int) (width - PADDING * 2))
                    .setAlignment(Layout.Alignment.ALIGN_NORMAL)
                    .setIncludePad(false)
                    .setLineSpacing(line - height(message), 1)
                    .build();
            float height = PADDING * 2 + HEADER + HEADER_GAP + lines.getHeight() + PILLS_TOP + pillsHeight();
            setMeasuredDimension(MeasureSpec.getSize(widthSpec), Math.round(height * density));
            cancel.text.setTextSize(16 * textScale);
            confirm.text.setTextSize(16 * textScale);
            boolean keyed = Math.max(cancel.keyedWidth(), confirm.keyedWidth()) <= half(width);
            cancel.fit(keyed, half(width));
            confirm.fit(keyed, half(width));
            measurePill(cancel, half(width));
            measurePill(confirm, half(width));
            if (library != null) measurePill(library, width - PADDING * 2);
            night = new LinearGradient(0, 0, 0, height, CARD_TOP, CARD_BOTTOM, Shader.TileMode.CLAMP);
            float center = PADDING + HEADER / 2;
            glow = new RadialGradient(center, center, width * .72f,
                    new int[] {alpha(content.glow, .34f), alpha(content.glow, .12f), alpha(content.glow, 0)}, null,
                    Shader.TileMode.CLAMP);
        }

        @Override
        protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
            float width = (right - left) / density;
            float y = (bottom - top) / density - PADDING - PILL_HEIGHT;
            place(cancel, PADDING, y);
            place(confirm, PADDING + half(width) + PILL_GAP, y);
            if (library != null) place(library, PADDING, y - PILL_GAP - PILL_HEIGHT);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            canvas.save();
            canvas.scale(density, density);
            float width = getWidth() / density;
            float height = getHeight() / density;
            fill.setStyle(Paint.Style.FILL);
            fill.setColor(Color.BLACK);
            for (Shader shader : new Shader[] {night, glow}) {
                fill.setShader(shader);
                canvas.drawRoundRect(0, 0, width, height, CARD_RADIUS, CARD_RADIUS, fill);
            }
            fill.setShader(null);
            fill.setStyle(Paint.Style.STROKE);
            fill.setStrokeWidth(1);
            fill.setColor(EDGE);
            canvas.drawRoundRect(.5f, .5f, width - .5f, height - .5f, CARD_RADIUS - .5f, CARD_RADIUS - .5f, fill);

            float left = PADDING;
            if (content.icon != null) {
                float edge = PADDING - ICON_INSET;
                fill.setColor(Color.BLACK);
                canvas.drawBitmap(content.icon, null, new RectF(edge, edge, edge + ICON_SIZE, edge + ICON_SIZE), fill);
                left += HEADER + 16;
            }
            float room = width - PADDING - left;
            float named = content.game.isEmpty() ? 0 : height(game) + 2;
            float top = PADDING + (HEADER - height(title) - named) / 2;
            line(canvas, content.title, left, top, room, title);
            if (named > 0) line(canvas, content.game, left, top + height(title) + 2, room, game);
            canvas.translate(PADDING, PADDING + HEADER + HEADER_GAP);
            lines.draw(canvas);
            canvas.restore();
        }
    }

    /**
     * A launcher pill: key badge at the left, label halfway between the pill's centre and that of the room beside the
     * badge.
     */
    private final class Pill extends View {
        private final String label;
        private final int value;
        private final TextPaint text = paint(16, 800, INK);
        private final Paint shape = new Paint(Paint.ANTI_ALIAS_FLAG);
        private boolean keyed = true; // off where the label needs the room

        Pill(Context context, String label, int value) {
            super(context);
            this.label = label;
            this.value = value;
            setContentDescription(label);
            setFocusable(true);
            setDefaultFocusHighlightEnabled(false);
            setOnClickListener(view -> choose(value));
        }

        float keyedWidth() {
            return KEY_INSET + KEY_SIZE + KEY_GAP + text.measureText(label) + LABEL_INSET;
        }

        /** Without its key a label still too wide, as with a large system font, is set smaller. */
        void fit(boolean key, float width) {
            keyed = key;
            float wide = text.measureText(label);
            float room = width - LABEL_INSET * 2;
            if (!key && wide > room) text.setTextSize(text.getTextSize() * room / wide * .96f);
        }

        @Override
        public CharSequence getAccessibilityClassName() {
            return Button.class.getName();
        }

        @Override
        protected void drawableStateChanged() {
            super.drawableStateChanged();
            invalidate();
        }

        @Override
        protected void onDraw(Canvas canvas) {
            boolean lit = isPressed();
            int back = lit ? GLASS_LIT : GLASS;
            int ink = INK;
            int key = KEY;
            int keyInk = KEY_INK;
            if (value == CANCEL) {
                back = lit ? YELLOW_LIT : YELLOW;
                ink = key = YELLOW_INK;
                keyInk = YELLOW;
            } else if (value == CONFIRM && lit) {
                back = keyInk = DANGER;
                ink = key = DANGER_INK;
            }
            canvas.scale(density, density);
            canvas.translate(RING, RING);
            float width = getWidth() / density - RING * 2;
            float radius = PILL_HEIGHT / 2;
            shape.setStyle(Paint.Style.FILL);
            shape.setColor(back);
            canvas.drawRoundRect(0, 0, width, PILL_HEIGHT, radius, radius, shape);
            shape.setStrokeWidth(2);
            if (isFocused()) { // a keyboard or gamepad; touch leaves nothing focused
                shape.setStyle(Paint.Style.STROKE);
                shape.setColor(YELLOW);
                canvas.drawRoundRect(-4, -4, width + 4, PILL_HEIGHT + 4, radius + 4, radius + 4, shape);
            }
            float edge = 0;
            float start = LABEL_INSET;
            if (keyed) {
                float x = KEY_INSET + KEY_SIZE / 2;
                shape.setStyle(Paint.Style.FILL);
                shape.setColor(key);
                canvas.drawCircle(x, radius, KEY_SIZE / 2, shape);
                shape.setColor(keyInk);
                drawGlyph(canvas, x, radius);
                edge = KEY_INSET + KEY_SIZE;
                start = edge + KEY_GAP;
            }
            text.setColor(ink);
            float wide = Math.min(text.measureText(label), width - LABEL_INSET - start);
            float center = (width / 2 + (edge + width) / 2) / 2;
            line(canvas, label, Math.max(start, center - wide / 2), radius - height(text) / 2, wide + .5f, text);
        }

        private void drawGlyph(Canvas canvas, float x, float y) {
            shape.setStrokeWidth(2.4f);
            shape.setStrokeCap(Paint.Cap.ROUND);
            shape.setStrokeJoin(Paint.Join.ROUND);
            shape.setStyle(Paint.Style.STROKE);
            if (value == CONFIRM) { // power sign
                canvas.drawArc(x - 6.4f, y - 5.9f, x + 6.4f, y + 6.9f, -55, 290, false, shape);
                canvas.drawLine(x, y - 7.5f, x, y - .5f, shape);
            } else if (value == CANCEL) { // play: the game goes on
                Path play = new Path();
                play.moveTo(x - 3.6f, y - 5.4f);
                play.lineTo(x + 5.6f, y);
                play.lineTo(x - 3.6f, y + 5.4f);
                play.close();
                canvas.drawPath(play, shape);
                shape.setStyle(Paint.Style.FILL);
                canvas.drawPath(play, shape);
            } else { // the library's grid of icons
                shape.setStrokeWidth(2);
                for (int i = 0; i < 4; ++i) {
                    float left = x + (i % 2 == 0 ? -6.5f : 1.5f);
                    float top = y + (i < 2 ? -6.5f : 1.5f);
                    canvas.drawRoundRect(left, top, left + 5, top + 5, 1.3f, 1.3f, shape);
                }
            }
        }
    }
}
