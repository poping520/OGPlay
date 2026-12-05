/* The unified guest bridge contains only ICU and ZIP adapters. */
#include <jni.h>
extern int ogplay_icu_on_load(JNIEnv*);
extern void ogplay_icu_release(void);

JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    JNIEnv* env = 0;
    if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK || !env || !ogplay_icu_on_load(env)) return JNI_ERR;
    return JNI_VERSION_1_6;
}

__attribute__((destructor)) static void release_bridge(void) {
    ogplay_icu_release();
}
