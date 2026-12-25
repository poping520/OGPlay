package org.ogplay.probe;

import org.json.JSONException;
import org.json.JSONObject;

final class XHookProbe extends Probe {
    static final String ID = "native.xhook.strlen";

    XHookProbe() {
        super(ID, "in_scope", false, "xhook_register", "xhook_refresh", "xhook_clear",
                "xhook_enable_sigsegv_protection", "sigaction", "strlen", "mprotect");
    }

    private static synchronized native int[] measure(boolean protection);

    @Override Outcome run(ProbeSession session) throws JSONException {
        System.loadLibrary("xhook");
        System.loadLibrary("ogstrlen");
        int[] v = measure(true);
        Outcome result = evaluate(v);
        // A failed synchronous init never scans the PLT. Isolate it without masking the default failure.
        if (v[7] == 0 && v[8] != 0) {
            Outcome diagnostic = evaluate(measure(false));
            ((JSONObject) result.observed).put("without_sigsegv_protection", diagnostic.observed);
        }
        return result;
    }

    private static Outcome evaluate(int[] v) throws JSONException {
        return new Checks()
                .require("baseline", v[0] == 5 && v[4] == 0)
                .require("install", v[7] == 0 && v[8] == 0)
                .require("callback_once", v[5] == 1)
                .require("original_result", v[3] == 5)
                .require("doubled_length", v[1] == 10)
                .require("restore", v[9] == 0 && v[10] == 0)
                .require("restored_length", v[2] == 5 && v[6] == 0)
                .outcome(obj("input", "Hello", "before", v[0], "hooked", v[1], "restored", v[2], "original", v[3],
                                "hits_before", v[4], "hits_hooked", v[5], "hits_restored", v[6],
                                "register", v[7], "refresh", v[8], "restore_register", v[9], "restore_refresh", v[10],
                                "refresh_errno", v[11], "restore_errno", v[12]),
                        obj("before", 5, "hooked", 10, "restored", 5, "original", 5,
                                "hits_before", 0, "hits_hooked", 1, "hits_restored", 0,
                                "register", 0, "refresh", 0, "restore_register", 0, "restore_refresh", 0),
                        "strlen(\"Hello\") should return 5 before xHook, 10 while hooked and 5 after restoration");
    }
}
