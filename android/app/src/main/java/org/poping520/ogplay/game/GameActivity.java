package org.poping520.ogplay.game;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Bitmap;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.SurfaceHolder;
import android.hardware.Sensor;
import android.hardware.display.DisplayManager;

import org.poping520.ogplay.runtime.RuntimeData;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.nio.charset.StandardCharsets;
import java.util.concurrent.CountDownLatch;

/** Runs one game in the :game process; the native runtime starts from SDL_main. */
public final class GameActivity extends SDLActivity {
    private static final String EXTRA_ARGUMENTS = "org.poping520.ogplay.extra.ARGUMENTS";
    private static final String ACTION_RESUME = "org.poping520.ogplay.action.RESUME_GAME";
    private static final String ACTION_QUIT = "org.poping520.ogplay.action.QUIT_GAME";

    /** The launcher's launch plan: the run-apk options exactly as the native side formatted them. */
    public static Intent intent(Context context, String[] arguments) {
        return new Intent(context, GameActivity.class).putExtra(EXTRA_ARGUMENTS, arguments);
    }

    /** Back to the running game: its single-instance task comes to the front with the game as it was. */
    public static Intent resume(Context context) {
        return new Intent(context, GameActivity.class).setAction(ACTION_RESUME);
    }

    /** For the launcher to close the running game (a broadcast, so the game does not first come to the front). */
    public static Intent quit(Context context) {
        return new Intent(ACTION_QUIT).setPackage(context.getPackageName());
    }

    // Leaves through the game's own quit path, as its close confirmation does: the session ends and its saves and
    // run report are written. SDL wakes its thread for this even while the game is in the background.
    private final BroadcastReceiver quitReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            SDLActivity.nativeSendQuit();
            dismissCloseDialog();
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        RuntimeData.publishEnvironment(this);
        super.onCreate(savedInstanceState);
        // A resume that finds no game (the process ended meanwhile) has nothing to show.
        if (ACTION_RESUME.equals(getIntent().getAction())) {
            finish();
            return;
        }
        IntentFilter filter = new IntentFilter(ACTION_QUIT);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(quitReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            registerReceiver(quitReceiver, filter);
        }
        quitRegistered = true;
        displays = (DisplayManager) getSystemService(DISPLAY_SERVICE);
        displays.registerDisplayListener(displayListener, null);
    }

    // SDL's default surface keeps an accelerometer listener just to notice display rotation.
    // Motion input is demand-driven instead; DisplayListener covers rotations without sensor power.
    @Override protected SDLSurface createSDLSurface(Context context) {
        gameSurface = new SDLSurface(context) {
            @Override public void surfaceCreated(SurfaceHolder holder) {
                super.surfaceCreated(holder);
                nativeSurfaceDidChange(false);
            }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                nativeSurfaceWillChange();
                super.surfaceChanged(holder, format, width, height);
                nativeSurfaceDidChange(width > 0 && height > 0);
            }
            @Override public void surfaceDestroyed(SurfaceHolder holder) {
                nativeSurfaceWillChange();
                super.surfaceDestroyed(holder);
                nativeSurfaceDidChange(false);
            }
            @Override protected void enableSensor(int type, boolean enabled) {
                if (type != Sensor.TYPE_ACCELEROMETER || !enabled) super.enableSensor(type, enabled);
            }
        };
        return gameSurface;
    }
    private SDLSurface gameSurface;
    private static native void nativeSurfaceWillChange();
    private static native void nativeSurfaceDidChange(boolean available);
    private DisplayManager displays;
    private final DisplayManager.DisplayListener displayListener = new DisplayManager.DisplayListener() {
        public void onDisplayAdded(int id) {}
        public void onDisplayRemoved(int id) {}
        public void onDisplayChanged(int id) {
            int rotation = SDLActivity.getCurrentRotation();
            if (rotation != mCurrentRotation) {
                mCurrentRotation = rotation;
                SDLActivity.onNativeRotationChanged(rotation);
            }
        }
    };

    private boolean quitRegistered;

    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL3", "ogplay_android"};
    }

    @Override
    protected String[] getArguments() {
        String[] arguments = getIntent().getStringArrayExtra(EXTRA_ARGUMENTS);
        return arguments != null ? arguments : new String[0];
    }

    /** Text for the key hints (hal/android/host_text.cpp), called on the SDL thread; see HostText.mask. */
    @SuppressWarnings("unused")
    public Object[] textMask(byte[] text, float pixels, int weight, byte[] language) {
        return HostText.mask(this, new String(text, StandardCharsets.UTF_8), pixels, weight,
                new String(language, StandardCharsets.UTF_8));
    }

    /**
     * The native close confirmation (hal/android/close_dialog.cpp), called on the SDL thread, which waits for the
     * player. texts holds UTF-8: title, game name, message, close, cancel, library, language tag; icon is a square
     * ARGB picture or empty. Returns a CloseDialog answer, or -1 when the dialog could not be shown.
     */
    @SuppressWarnings("unused")
    public int confirmClose(byte[][] texts, int[] icon, int iconSize, int glow) throws InterruptedException {
        CloseDialog.Content content = new CloseDialog.Content();
        content.title = new String(texts[0], StandardCharsets.UTF_8);
        content.game = new String(texts[1], StandardCharsets.UTF_8);
        content.message = new String(texts[2], StandardCharsets.UTF_8);
        content.confirm = new String(texts[3], StandardCharsets.UTF_8);
        content.cancel = new String(texts[4], StandardCharsets.UTF_8);
        content.library = new String(texts[5], StandardCharsets.UTF_8);
        content.language = new String(texts[6], StandardCharsets.UTF_8);
        content.icon = icon.length > 0
                ? Bitmap.createBitmap(icon, iconSize, iconSize, Bitmap.Config.ARGB_8888) : null;
        content.glow = glow;
        int[] answer = {-1};
        CountDownLatch answered = new CountDownLatch(1);
        runOnUiThread(() -> {
            try {
                CloseDialog dialog = new CloseDialog(this, content);
                dialog.setOnDismissListener(closed -> {
                    closeDialog = null;
                    answer[0] = dialog.answer();
                    answered.countDown();
                });
                dialog.show();
                closeDialog = dialog;
            } catch (RuntimeException error) { // the activity is going away
                Log.w("OGPlay", "close dialog unavailable", error);
                answered.countDown();
            }
        });
        answered.await();
        return answer[0];
    }

    private CloseDialog closeDialog; // while one is up; UI thread

    // The SDL thread waits for the dialog; leaving the game any other way must not wait for the player.
    private void dismissCloseDialog() {
        if (closeDialog != null) closeDialog.dismiss();
    }

    /**
     * Called by the native close confirmation ("回到游戏库"): the launcher's task comes forward as from its home screen
     * icon, and this game stays paused in its own task.
     */
    @SuppressWarnings("unused")
    public void showLibrary() {
        runOnUiThread(() -> {
            Intent launcher = getPackageManager().getLaunchIntentForPackage(getPackageName());
            if (launcher != null) startActivity(launcher);
        });
    }

    @Override
    protected void onPause() {
        nativeSurfaceWillChange();
        HostWebContent.lifecycle(true);
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (gameSurface != null) nativeSurfaceDidChange(gameSurface.getHolder().getSurface().isValid());
        HostWebContent.lifecycle(false);
    }

    @Override
    protected void onDestroy() {
        dismissCloseDialog();
        if (displays != null) displays.unregisterDisplayListener(displayListener);
        HostWebContent.closeAll();
        if (quitRegistered) unregisterReceiver(quitReceiver);
        super.onDestroy();
        // Native state is process-wide; the next game starts from a new process.
        System.exit(0);
    }
}
