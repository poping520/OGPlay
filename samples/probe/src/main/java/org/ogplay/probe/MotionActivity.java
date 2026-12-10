package org.ogplay.probe;

import android.app.Activity;
import android.content.pm.ActivityInfo;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Bundle;
import android.os.Handler;
import android.util.Log;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import org.json.JSONArray;
import org.json.JSONObject;

/** Interactive input inspection, deliberately outside the Probe test-ID/baseline protocol. */
public final class MotionActivity extends Activity implements SensorEventListener {
    private final int[] types = {1, 2, 4, 9, 11, 3};
    private final float[][] values = new float[12][];
    private final Handler handler = new Handler();
    private SensorManager sensors;
    private TextView text;
    private Balls balls;
    private Button toggle;
    private boolean resumed, enabled = true, subscribed;
    private float[] ndk = new float[4];
    private final Runnable refresh = new Runnable() {
        public void run() {
            if (subscribed) ndk = NativeProbe.motionRead();
            render();
            handler.postDelayed(this, 500);
        }
    };

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        sensors = (SensorManager) getSystemService(SENSOR_SERVICE);
        NativeProbe.load();
        ScrollView scroll = new ScrollView(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(12, 8, 12, 8);
        root.setBackgroundColor(0xff111820);
        scroll.addView(root);
        TextView title = new TextView(this);
        title.setText(R.string.motion_live);
        title.setTextColor(0xffedf3fa);
        title.setTextSize(20);
        root.addView(title);
        LinearLayout row = new LinearLayout(this);
        root.addView(row);
        direction(row, R.string.motion_portrait, ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        direction(row, R.string.motion_landscape, ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE);
        LinearLayout reverse = new LinearLayout(this);
        root.addView(reverse);
        direction(reverse, R.string.motion_reverse_landscape, ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE);
        direction(reverse, R.string.motion_sensor_landscape, ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
        text = new TextView(this);
        text.setTextColor(0xffedf3fa);
        text.setTextSize(13);
        root.addView(text);
        balls = new Balls();
        root.addView(balls, new LinearLayout.LayoutParams(-1, (int)(150*getResources().getDisplayMetrics().density)));
        TextView legend = new TextView(this);
        legend.setText(R.string.motion_legend);
        legend.setTextColor(0xffa6b5c4);
        root.addView(legend);
        LinearLayout footer = new LinearLayout(this);
        root.addView(footer);
        toggle = new Button(this);
        toggle.setText(R.string.motion_pause);
        toggle.setOnClickListener(new View.OnClickListener() {
            public void onClick(View view) {
                enabled = !enabled;
                subscribe();
                toggle.setText(enabled ? R.string.motion_pause : R.string.motion_resume);
                render();
            }
        });
        footer.addView(toggle, new LinearLayout.LayoutParams(0,-2,1));
        Button back = new Button(this);
        back.setText(R.string.back);
        back.setOnClickListener(new View.OnClickListener() { public void onClick(View v) { finish(); } });
        footer.addView(back, new LinearLayout.LayoutParams(0,-2,1));
        setContentView(scroll);
    }

    private void direction(LinearLayout row, int label, final int orientation) {
        Button button = new Button(this);
        button.setText(label);
        button.setOnClickListener(new View.OnClickListener() {
            public void onClick(View view) { setRequestedOrientation(orientation); }
        });
        row.addView(button, new LinearLayout.LayoutParams(0,-2,1));
    }
    @Override protected void onResume() {
        super.onResume(); resumed = true; subscribe(); handler.post(refresh);
    }
    @Override protected void onPause() {
        resumed = false; subscribe(); handler.removeCallbacks(refresh); super.onPause();
    }
    private void subscribe() {
        boolean wanted = resumed && enabled;
        if (wanted == subscribed) return;
        subscribed = wanted;
        if (wanted) {
            for (int type : types) {
                Sensor sensor = sensors.getDefaultSensor(type);
                if (sensor != null) sensors.registerListener(this, sensor, 20000);
            }
            NativeProbe.motionOpen();
        } else {
            sensors.unregisterListener(this);
            NativeProbe.motionClose();
        }
    }
    public void onSensorChanged(SensorEvent event) { values[event.sensor.getType()] = event.values.clone(); }
    public void onAccuracyChanged(Sensor sensor, int accuracy) {}
    @Override public void onConfigurationChanged(Configuration configuration) {
        super.onConfigurationChanged(configuration); render();
    }
    private float[] screen(float x, float y, int rotation) {
        switch (rotation) {
            case 1: return new float[]{-y,x};
            case 2: return new float[]{-x,-y};
            case 3: return new float[]{y,-x};
            default: return new float[]{x,y};
        }
    }
    private JSONArray array(float[] data) throws Exception {
        JSONArray result = new JSONArray();
        if (data != null) for (float value : data) result.put((double)value);
        return result;
    }
    private String shortValues(float[] data) {
        StringBuilder result = new StringBuilder("[");
        if (data != null) for (int i = 0; i < data.length; ++i) {
            if (i != 0) result.append(", ");
            result.append(Math.round(data[i]*1000.0f)/1000.0f);
        }
        return result.append("]").toString();
    }
    private void render() {
        if (text == null) return;
        try {
            int rotation = getWindowManager().getDefaultDisplay().getRotation();
            int orientation = getResources().getConfiguration().orientation;
            float[] a = values[1] == null ? new float[3] : values[1];
            float[] standard = screen(a[0], a[1], rotation);
            float[] legacy = orientation == Configuration.ORIENTATION_LANDSCAPE
                    ? new float[]{-a[1],a[0]} : new float[]{a[0],a[1]};
            JSONObject log = new JSONObject();
            log.put("rotation", rotation); log.put("orientation", orientation); log.put("active", subscribed);
            StringBuilder display = new StringBuilder("Display.rotation="+rotation+"  Configuration.orientation="+orientation);
            int[] labels = {R.string.motion_accel, R.string.motion_magnetic, R.string.motion_gyro,
                    R.string.motion_gravity, R.string.motion_vector, R.string.motion_orientation};
            for (int i = 0; i < types.length; ++i) {
                int type = types[i];
                log.put("type"+type, array(values[type]));
                display.append("\n").append(getString(labels[i])).append(": ").append(shortValues(values[type]));
            }
            log.put("ndk", array(ndk)); log.put("standard",array(standard)); log.put("legacy",array(legacy));
            display.append("\nNDK accel: ").append(shortValues(ndk));
            text.setText(display.toString());
            balls.standard = standard; balls.legacy = legacy; balls.invalidate();
            Log.i("OGMotion", log.toString());
        } catch (Exception error) { Log.e("OGMotion", "render",error); }
    }
    private final class Balls extends View {
        final Paint paint = new Paint();
        float[] standard = new float[2], legacy = new float[2];
        Balls() { super(MotionActivity.this); }
        @Override protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            float mid = getWidth()/2.0f, cy = getHeight()/2.0f;
            for (int i = 0; i < 2; ++i) {
                float cx = mid*(i+0.5f);
                paint.setColor(0xff293d50); canvas.drawCircle(cx,cy,Math.min(mid,getHeight())*0.40f,paint);
                float[] vector = i == 0 ? standard : legacy;
                float scale = Math.min(mid,getHeight())*0.035f;
                // A level ball moves down the incline: gravity opposes the measured support force.
                paint.setColor(i == 0 ? 0xff78c6f0 : 0xffffbd66);
                canvas.drawCircle(cx-vector[0]*scale,cy+vector[1]*scale,12,paint);
            }
        }
    }
}
