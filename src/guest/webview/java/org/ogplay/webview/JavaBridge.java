package org.ogplay.webview;

import android.webkit.JavascriptInterface;
import org.json.JSONArray;
import org.json.JSONObject;
import java.lang.reflect.Array;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Locale;
import java.util.Map;

/** Conversions follow Chromium 30 java_bound_object.cc, including its legacy quirks. */
final class JavaBridge {
    private static final class Generation {
        final Map<String, Object> objects = new HashMap<String, Object>();
        final IdentityHashMap<Object, String> ids = new IdentityHashMap<Object, String>();
        int sequence;
    }

    private final Map<String, Generation> generations = new HashMap<String, Generation>();
    private int sequence;
    private final boolean annotations;

    JavaBridge(int targetSdk) { annotations = targetSdk >= 17; }

    private boolean exposed(Method method) {
        return Modifier.isPublic(method.getModifiers()) &&
            (!annotations || method.isAnnotationPresent(JavascriptInterface.class));
    }

    private JSONObject bind(Generation generation, Object object) throws Exception {
        String id = generation.ids.get(object);
        if (id == null) {
            id = Integer.toString(++generation.sequence);
            generation.ids.put(object, id);
            generation.objects.put(id, object);
        }
        JSONArray methods = new JSONArray();
        for (Method method : object.getClass().getMethods())
            if (exposed(method)) methods.put(method.getName());
        return new JSONObject().put("id", id).put("methods", methods);
    }

    synchronized String prepare(Map<String, Object> objects) {
        String id = Integer.toString(++sequence);
        Generation generation = new Generation();
        generations.put(id, generation);
        StringBuilder script = new StringBuilder("(()=>{const cache=new Map(),ids=new WeakMap();const generation=");
        script.append(JSONObject.quote(id)).append(";");
        script.append(
            "function encode(v,element=false){const t=typeof v;if(t==='number')return {t,v:Number.isFinite(v)?v:String(v),i:Number.isInteger(v)&&v>=-2147483648&&v<=2147483647&&!Object.is(v,-0)};"
            +
            "if(v===null)return {t:'null'};if(t!=='object'&&t!=='function')return {t,v};if(ids.has(v))return {t:'java',v:ids.get(v)};"
            +
            "const n=v.length;if(!element&&typeof n==='number'&&Number.isFinite(n)&&n>=0&&n<=2147483647){if(n>1048576)throw new RangeError('JavaBridge array budget exceeded');return {t:'object',a:Array.from({length:Math.trunc(n)},(_,i)=>encode(v[i],true))}}return {t:'object'}};"
            +
            "function wrap(spec){if(cache.has(spec.id))return cache.get(spec.id);const object={};cache.set(spec.id,object);ids.set(object,spec.id);"
            +
            "for(const method of spec.methods)object[method]=function(...args){const r=JSON.parse(prompt('__ogplay_java_bridge__',JSON.stringify({g:generation,o:spec.id,m:method,a:args.map(v=>encode(v))})));if(r.error)throw new Error(r.error);return r.void?undefined:r.object?wrap(r.object):r.number?Number(r.number):r.value};return object};");
        try {
            for (Map.Entry<String, Object> entry : objects.entrySet())
                script.append("window[")
                    .append(JSONObject.quote(entry.getKey()))
                    .append("]=wrap(")
                    .append(bind(generation, entry.getValue()))
                    .append(");");
        } catch (Exception error) {
            throw new IllegalStateException(error);
        }
        return script.append("})();").toString();
    }

    synchronized void clear() { generations.clear(); }

    String invoke(String request) {
        try {
            JSONObject call = new JSONObject(request);
            Generation generation;
            Object object;
            synchronized (this) {
                generation = generations.get(call.getString("g"));
                object = generation == null ? null : generation.objects.get(call.getString("o"));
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
                values[i] = convert(generation, arguments.getJSONObject(i), types[i], true);
            JSONObject reply = new JSONObject();
            // Chromium 30 does not invoke methods declared to return arrays.
            if (selected.getReturnType().isArray()) return reply.put("void", true).toString();
            Object result = selected.invoke(object, values);
            Class<?> type = selected.getReturnType();
            if (type == Void.TYPE || (type == String.class && result == null))
                reply.put("void", true);
            else if (result == null)
                reply.put("value", JSONObject.NULL);
            else if (type == Character.TYPE)
                reply.put("value", (int)((Character)result).charValue());
            else if (type.isPrimitive() || type == String.class) {
                if ((result instanceof Double && (Double.isNaN((Double)result) || Double.isInfinite((Double)result))) ||
                    (result instanceof Float && (Float.isNaN((Float)result) || Float.isInfinite((Float)result))))
                    reply.put("number", result.toString());
                else
                    reply.put("value", result);
            } else {
                synchronized (this) {
                    reply.put("object", bind(generation, result));
                }
            }
            return reply.toString();
        } catch (Exception error) {
            Throwable cause = error instanceof InvocationTargetException ? error.getCause() : error;
            return "{\"error\":" + JSONObject.quote(cause.toString()) + "}";
        }
    }

    private static String numberString(double number, boolean integer) {
        if (integer) return Integer.toString((int)number);
        if (Double.isNaN(number)) return "nan";
        if (Double.isInfinite(number)) return number < 0 ? "-inf" : "inf";
        String value = String.format(Locale.US, "%.6g", number);
        int exponent = value.indexOf('e');
        String suffix = exponent < 0 ? "" : value.substring(exponent);
        String digits = exponent < 0 ? value : value.substring(0, exponent);
        if (digits.indexOf('.') >= 0) {
            while (digits.endsWith("0"))
                digits = digits.substring(0, digits.length() - 1);
            if (digits.endsWith(".")) digits = digits.substring(0, digits.length() - 1);
        }
        return digits + suffix;
    }

    private static Object convert(Generation generation, JSONObject argument, Class<?> type, boolean stringify)
        throws Exception {
        String kind = argument.getString("t");
        Object value = argument.opt("v");
        boolean nil = "null".equals(kind) || "undefined".equals(kind);
        double number = "number".equals(kind) ? Double.parseDouble(String.valueOf(value)) : 0;
        if (type == String.class) {
            if ("string".equals(kind)) return value;
            if ("null".equals(kind) || !stringify) return null;
            if ("number".equals(kind)) return numberString(number, argument.optBoolean("i"));
            if ("boolean".equals(kind)) return String.valueOf(value);
            return "undefined";
        }
        if (type == Boolean.TYPE) return "boolean".equals(kind) && Boolean.TRUE.equals(value);
        if (type == Double.TYPE) return number;
        if (type == Float.TYPE) return (float)number;
        if (type == Long.TYPE) return (long)number;
        if (type == Integer.TYPE) return (int)number;
        if (type == Short.TYPE) return (short)(int)number;
        if (type == Byte.TYPE) return (byte)(int)number;
        if (type == Character.TYPE)
            return "number".equals(kind) && argument.optBoolean("i") ? (char)(int)number : (char)0;
        if (type.isArray()) {
            Class<?> element = type.getComponentType();
            if (nil || element.isArray() || (!element.isPrimitive() && element != String.class)) return null;
            JSONArray values = argument.optJSONArray("a");
            if (values == null) return null;
            Object array = Array.newInstance(element, values.length());
            for (int i = 0; i < values.length(); ++i)
                Array.set(array, i, convert(generation, values.getJSONObject(i), element, false));
            return array;
        }
        return "java".equals(kind) ? generation.objects.get(String.valueOf(value)) : null;
    }
}
