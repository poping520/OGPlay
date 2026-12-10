package org.ogplay.fixture.window;

import android.app.Activity;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.os.Bundle;
import android.os.Binder;
import android.view.Display;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import android.view.View;

public class ConfigActivity extends Activity {
    public static int creates, changes, restored, order, width, height, metricWidth, orientation;
    public static int nextOrientation, watcherCommand, notifications, notifiedRotation = -1;
    public static int displayRotation, windowRotation, initialDisplayRotation, initialWindowRotation;
    public static int watchRotation, callbackDisplayRotation, callbackChanges, callbackCreates;
    private static final Binder watcherBinder = new Binder();
    private Object windowManager;
    private Class<?> windowType, watcherType;
    private Display display;

    private void readRotation() {
        try {
            displayRotation = display.getRotation();
            windowRotation = (Integer) windowType.getMethod("getRotation").invoke(windowManager);
        } catch (Exception e) { throw new RuntimeException(e); }
    }
    private Object newWatcher() {
        return Proxy.newProxyInstance(getClassLoader(), new Class<?>[]{watcherType}, new InvocationHandler() {
            public Object invoke(Object proxy, Method method, Object[] args) {
                if (method.getName().equals("asBinder")) return watcherBinder;
                if (method.getName().equals("onRotationChanged")) {
                    ++notifications;
                    notifiedRotation = (Integer) args[0];
                    callbackDisplayRotation = display.getRotation();
                    callbackChanges = changes;
                    callbackCreates = creates;
                    return null;
                }
                throw new AssertionError(method.getName());
            }
        });
    }
    private void command() {
        try {
            if (watcherCommand == 1) {
                // Do not retain the proxy: the service registration must keep it alive.
                watchRotation = (Integer) windowType.getMethod("watchRotation", watcherType)
                        .invoke(windowManager, newWatcher());
            } else if (watcherCommand == 2) {
                // A different interface object with the same Binder must remove every registration.
                windowType.getMethod("removeRotationWatcher", watcherType).invoke(windowManager, newWatcher());
            } else if (watcherCommand == 4) {
                Runtime.getRuntime().gc();
            } else if (watcherCommand == 0) {
                order = 0;
                setRequestedOrientation(nextOrientation);
            }
            readRotation();
        } catch (Exception e) { throw new RuntimeException(e); }
    }
    private void event(int value) { order = order * 10 + value; }
    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        ++creates;
        try {
            windowType = Class.forName("android.view.IWindowManager");
            watcherType = Class.forName("android.view.IRotationWatcher");
            Object binder = Class.forName("android.os.ServiceManager").getMethod("getService", String.class)
                    .invoke(null, "window");
            windowManager = Class.forName("android.view.IWindowManager$Stub")
                    .getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            display = getWindowManager().getDefaultDisplay();
            readRotation();
            initialDisplayRotation = displayRotation;
            initialWindowRotation = windowRotation;
        } catch (Exception e) { throw new RuntimeException(e); }
        if (saved != null) { event(1); restored = saved.getInt("value"); }
        View content = new View(this) {
            @Override protected void onDraw(Canvas canvas) {
                canvas.drawColor(0xff20a040);
                width = getWidth(); height = getHeight();
                metricWidth = getResources().getDisplayMetrics().widthPixels;
                orientation = getResources().getConfiguration().orientation;
                readRotation();
            }
            @Override public boolean performClick() {
                super.performClick(); return true;
            }
        };
        content.setOnClickListener(new View.OnClickListener() {
            public void onClick(View v) { command(); }
        });
        setContentView(content);
    }
    @Override protected void onStart() { super.onStart(); if (creates > 1) event(2); }
    @Override protected void onResume() { super.onResume(); if (creates > 1) event(3); }
    @Override protected void onPause() { event(4); super.onPause(); }
    @Override protected void onSaveInstanceState(Bundle out) { event(5); out.putInt("value", 73); super.onSaveInstanceState(out); }
    @Override protected void onStop() { event(6); super.onStop(); }
    @Override protected void onDestroy() { event(7); super.onDestroy(); }
    @Override protected void onRestoreInstanceState(Bundle saved) { super.onRestoreInstanceState(saved); event(8); }
    @Override public void onConfigurationChanged(Configuration config) { super.onConfigurationChanged(config); ++changes; }
}
