package org.ogplay.probe;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;

/** Deliberate, repeatable probe bugs for checking how the host reports a guest crash. */
final class CrashTest {
    private CrashTest() {}

    static void choose(Activity activity) {
        String[] kinds = {activity.getString(R.string.crash_java), activity.getString(R.string.crash_native)};
        new AlertDialog.Builder(activity).setTitle(R.string.crash_test)
                .setItems(kinds, new DialogInterface.OnClickListener() {
                    @Override public void onClick(DialogInterface dialog, int which) {
                        if (which == 0) throwUncaught();
                        else writeNull();
                    }
                }).setNegativeButton(android.R.string.cancel, null).show();
    }

    private static void throwUncaught() {
        throw new IllegalStateException("Probe crash test: deliberate uncaught exception");
    }

    private static void writeNull() {
        NativeProbe.load();
        NativeProbe.writeNull();
    }
}
