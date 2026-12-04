package android.webkit;

public class JsPromptResult extends JsResult {
    public JsPromptResult(ResultReceiver receiver) { super(receiver); }

    public String getStringResult() { return null; }

    public void confirm(String value) {}
}
