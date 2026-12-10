#include "launcher_task.h"

#include <SDL3/SDL.h>
#include <jni.h>

namespace ogplay::hal::android {

void ShowLauncherTask() noexcept {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env == nullptr || activity == nullptr) return;
    const jclass type = env->GetObjectClass(activity);
    if (const jmethodID show = env->GetMethodID(type, "showLibrary", "()V")) env->CallVoidMethod(activity, show);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
}

}  // namespace ogplay::hal::android
