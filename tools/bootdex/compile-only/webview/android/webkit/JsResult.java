package android.webkit;

public class JsResult {
    public interface ResultReceiver {
        void onJsResultComplete(JsResult result);
    }

    public JsResult(ResultReceiver receiver) {}

    public final boolean getResult() { return false; }

    public final void confirm() {}

    public final void cancel() {}
}
