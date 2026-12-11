/* SPDX-License-Identifier: Apache-2.0
 * Standalone Dalvik JNI probes. Oracles cite vm/Jni.cpp (Android 4.4).
 */
package probe;
import static probe.NativeSupport.*;
final class RegistrationCases implements CaseGroup {
    public static class ExportTarget { public static native int value(); }
    public static class DynamicOnly { public static native int value(); }
    public static class RebindTarget { public static native int value(); }
    public static class DuplicateTarget { public static native int value(); }
    public static class PartialTarget { public static native int value(); }
    private static native String registerTarget(Class target);
    private static native String unregister(Class target);
    private static native String rebind(Class target);
    private static native String duplicateInBatch(Class target);
    private static native String missingMethod(Class target);

    public String[] ids() {
        return new String[] {"registration.RegisterNatives.rebind",
                             "registration.RegisterNatives.duplicateInBatch",
                             "registration.RegisterNatives.missingMethod",
                             "registration.UnregisterNatives.export",
                             "registration.UnregisterNatives.dynamicOnly"};
    }
    public void run(String id) throws Throwable {
        // Jni.cpp:2459-2478: rebind and duplicate array entries both replace the target.
        if (id.equals("registration.RegisterNatives.rebind")) {
            check(rebind(RebindTarget.class));
            require(RebindTarget.value() == 43);
            return;
        }
        if (id.equals("registration.RegisterNatives.duplicateInBatch")) {
            check(duplicateInBatch(DuplicateTarget.class));
            require(DuplicateTarget.value() == 43);
            return;
        }
        // Jni.cpp:730-737,2470-2477: clearing the error leaves the first entry callable.
        if (id.equals("registration.RegisterNatives.missingMethod")) {
            check(missingMethod(PartialTarget.class));
            require(PartialTarget.value() == 29);
            return;
        }
        // Jni.cpp:2507-2516
        if (id.equals("registration.UnregisterNatives.export")) {
            check(registerTarget(ExportTarget.class));
            require(ExportTarget.value() == 29);
            check(unregister(ExportTarget.class));
            require(ExportTarget.value() == 17);
            return;
        }
        // Jni.cpp:2507-2516
        if (id.equals("registration.UnregisterNatives.dynamicOnly")) {
            check(registerTarget(DynamicOnly.class));
            require(DynamicOnly.value() == 29);
            check(unregister(DynamicOnly.class));
            try {
                DynamicOnly.value();
                throw new AssertionError("still registered");
            } catch (UnsatisfiedLinkError expected) {
            };
            return;
        }
        throw new IllegalArgumentException(id);
    }
}
