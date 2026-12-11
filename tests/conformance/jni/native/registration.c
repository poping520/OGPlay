/* SPDX-License-Identifier: Apache-2.0
 * Standalone Dalvik JNI probes. Oracles cite vm/Jni.cpp (Android 4.4).
 */
#include "probe.h"
static jint dynamic_value(JNIEnv *env, jclass unused) { return 29;
}

static jint replacement_value(JNIEnv* env, jclass unused) {
    return 43;
}

JNIEXPORT jstring JNICALL Java_probe_RegistrationCases_rebind(JNIEnv* env, jclass unused, jclass target) {
    /* Jni.cpp:2459-2478 and 759-765: re-registration replaces the old entry. */
    JNINativeMethod first = {"value", "()I", (void*)dynamic_value};
    JNINativeMethod second = {"value", "()I", (void*)replacement_value};
    if ((*env)->RegisterNatives(env, target, &first, 1) != JNI_OK) return failure(env, "first registration failed");
    return (*env)->RegisterNatives(env, target, &second, 1) == JNI_OK ? NULL : failure(env, "rebind failed");
}

JNIEXPORT jstring JNICALL Java_probe_RegistrationCases_duplicateInBatch(JNIEnv* env, jclass unused, jclass target) {
    /* Jni.cpp:2470-2477: array order is observable; the last target wins. */
    JNINativeMethod methods[] = {{"value", "()I", (void*)dynamic_value}, {"value", "()I", (void*)replacement_value}};
    return (*env)->RegisterNatives(env, target, methods, 2) == JNI_OK ? NULL : failure(env, "duplicate batch failed");
}

JNIEXPORT jstring JNICALL Java_probe_RegistrationCases_missingMethod(JNIEnv* env, jclass unused, jclass target) {
    /* Jni.cpp:730-737,2470-2477: JNI_ERR plus NoSuchMethodError; keep earlier entries. */
    JNINativeMethod methods[] = {{"value", "()I", (void*)dynamic_value}, {"missing", "()I", (void*)replacement_value}};
    jint status = (*env)->RegisterNatives(env, target, methods, 2);
    jboolean pending = (*env)->ExceptionCheck(env);
    if (status != JNI_ERR || !pending) {
        if (pending) (*env)->ExceptionClear(env);
        return failure(env, "missing method must return JNI_ERR with a pending exception");
    }
    return expect_exception(env, "java/lang/NoSuchMethodError");
}
JNIEXPORT jint JNICALL Java_probe_RegistrationCases_00024ExportTarget_value(JNIEnv *env,
                                                                            jclass unused) {
    return 17;
}
JNIEXPORT jstring JNICALL Java_probe_RegistrationCases_registerTarget(JNIEnv *env, jclass unused,
                                                                      jclass target) {
    /* Jni.cpp:2459-2478: register replaces native entry; Native.cpp:534 resolves it again after
     * unregister. */
    JNINativeMethod method = {"value", "()I", (void *)dynamic_value};
    return (*env)->RegisterNatives(env, target, &method, 1) == JNI_OK
               ? NULL
               : failure(env, "RegisterNatives failed");
}
JNIEXPORT jstring JNICALL Java_probe_RegistrationCases_unregister(JNIEnv *env, jclass unused,
                                                                  jclass target) {
    /* Jni.cpp:2507-2516 -> Native.cpp:516-544 resets to dvmResolveNativeMethod. */
    return (*env)->UnregisterNatives(env, target) == JNI_OK
               ? NULL
               : failure(env, "UnregisterNatives status");
}
