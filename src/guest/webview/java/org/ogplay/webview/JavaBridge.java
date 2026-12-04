package org.ogplay.webview;

import android.webkit.JavascriptInterface;
import org.json.JSONArray;
import org.json.JSONObject;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.HashMap;
import java.util.Map;

/** Page generations retain their injected objects until the next navigation. */
final class JavaBridge {
    private final Map<String, Map<String, Object>> generations = new HashMap<String, Map<String, Object>>();
    private int sequence;
    private final boolean annotations;

    JavaBridge(int targetSdk) { annotations = targetSdk >= 17; }

    private boolean exposed(Method method) {
        return Modifier.isPublic(method.getModifiers()) &&
            (!annotations || method.isAnnotationPresent(JavascriptInterface.class));
    }

    synchronized String prepare(Map<String, Object> objects) {
        String generation = Integer.toString(++sequence);
        generations.put(generation, new HashMap<String, Object>(objects));
        StringBuilder script = new StringBuilder();
        for (Map.Entry<String, Object> entry : objects.entrySet()) {
            String name = JSONObject.quote(entry.getKey());
            script.append("(()=>{const object={};");
            for (Method method : entry.getValue().getClass().getMethods()) {
                if (!exposed(method)) continue;
                String key = JSONObject.quote(method.getName());
                script.append("object[")
                    .append(key)
                    .append("]=function(...args){const r=JSON.parse(prompt('__ogplay_java_bridge__',JSON.stringify({g:")
                    .append(JSONObject.quote(generation))
                    .append(",o:")
                    .append(name)
                    .append(",m:")
                    .append(key)
                    .append(
                        ",a:args.map(v=>({t:typeof v,v:typeof v==='number'&&!Number.isFinite(v)?String(v):v}))})));if(r.error)throw new Error(r.error);return r.void?undefined:r.number?Number(r.number):r.value};");
            }
            script.append("window[").append(name).append("]=object})();");
        }
        return script.toString();
    }

    synchronized void clear() { generations.clear(); }

    String invoke(String request) {
        try {
            JSONObject call = new JSONObject(request);
            Object object;
            synchronized (this) {
                Map<String, Object> objects = generations.get(call.getString("g"));
                object = objects == null ? null : objects.get(call.getString("o"));
            }
            if (object == null) throw new IllegalStateException("JavaScript interface was released");
            JSONArray arguments = call.getJSONArray("a");
            Method selected = null;
            for (Method method : object.getClass().getMethods()) {
                if (exposed(method) && method.getName().equals(call.getString("m")) &&
                    method.getParameterTypes().length == arguments.length()) {
                    selected = method;
                    break;
                }
            }
            if (selected == null) throw new NoSuchMethodException(call.getString("m"));
            Class<?>[] types = selected.getParameterTypes();
            Object[] values = new Object[types.length];
            for (int i = 0; i < types.length; ++i)
                values[i] = convert(arguments.getJSONObject(i), types[i]);
            Object result = selected.invoke(object, values);
            JSONObject reply = new JSONObject();
            if (selected.getReturnType() == Void.TYPE)
                reply.put("void", true);
            else if (result == null)
                reply.put("value", JSONObject.NULL);
            else if (result instanceof Double && (Double.isNaN((Double)result) || Double.isInfinite((Double)result)) ||
                     result instanceof Float && (Float.isNaN((Float)result) || Float.isInfinite((Float)result)))
                reply.put("number", result.toString());
            else if (result instanceof String || result instanceof Boolean || result instanceof Number)
                reply.put("value", result);
            else
                throw new IllegalArgumentException("Unsupported JavaBridge return type: " + selected.getReturnType());
            return reply.toString();
        } catch (Exception error) {
            Throwable cause = error instanceof InvocationTargetException ? error.getCause() : error;
            return "{\"error\":" + JSONObject.quote(cause.toString()) + "}";
        }
    }

    private static Object convert(JSONObject argument, Class<?> type) throws Exception {
        String kind = argument.getString("t");
        Object value = argument.opt("v");
        boolean nil = value == null || value == JSONObject.NULL || "undefined".equals(kind);
        if (type == String.class) {
            if ("undefined".equals(kind)) return "undefined";
            return nil ? null : String.valueOf(value);
        }
        if (type == Boolean.TYPE) return "boolean".equals(kind) && Boolean.TRUE.equals(value);
        double number = "number".equals(kind) ? Double.parseDouble(String.valueOf(value)) : 0;
        if (type == Double.TYPE) return number;
        if (type == Float.TYPE) return (float)number;
        if (type == Long.TYPE) return (long)number;
        if (type == Integer.TYPE) return (int)number;
        if (type == Short.TYPE) return (short)(int)number;
        if (type == Byte.TYPE) return (byte)(int)number;
        if (type == Character.TYPE) return (char)(int)number;
        if (nil) return null;
        throw new IllegalArgumentException("Unsupported JavaBridge argument type: " + type);
    }
}
