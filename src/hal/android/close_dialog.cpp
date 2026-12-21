#include "close_dialog.h"

#include "../close_dialog_style.h"

#include <SDL3/SDL.h>
#include <array>
#include <jni.h>
#include <stdexcept>
#include <vector>

namespace ogplay::hal::android {

CloseAnswer ShowCloseDialog(const CloseConfirmation& text) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env == nullptr || activity == nullptr) throw std::runtime_error("close dialog requires the game activity");
    jint answer = -1;
    if (env->PushLocalFrame(24) == 0) {
        // Bytes, not NewStringUTF: a game's name may hold characters outside modified UTF-8.
        const std::array<std::string_view, 7> texts{
            text.title,         text.game_name,    text.library_label.empty() ? text.message : text.library_message,
            text.confirm_label, text.cancel_label, text.library_label,
            text.language};
        const auto size = static_cast<jsize>(texts.size());
        const jobjectArray strings = env->NewObjectArray(size, env->FindClass("[B"), nullptr);
        for (jsize i = 0; strings != nullptr && i < size; ++i) {
            const auto value = texts[static_cast<std::size_t>(i)];
            const auto length = static_cast<jsize>(value.size());
            const jbyteArray bytes = env->NewByteArray(length);
            if (bytes == nullptr) break;
            env->SetByteArrayRegion(bytes, 0, length, reinterpret_cast<const jbyte*>(value.data()));
            env->SetObjectArrayElement(strings, i, bytes);
        }
        std::vector<jint> pixels;  // ARGB, as android.graphics.Bitmap takes them
        const auto rgba = text.icon.rgba;
        pixels.reserve(rgba.size() / 4);
        for (std::size_t at = 0; at + 4 <= rgba.size(); at += 4)
            pixels.push_back(static_cast<jint>(std::uint32_t{rgba[at + 3]} << 24 | std::uint32_t{rgba[at]} << 16 |
                                               std::uint32_t{rgba[at + 1]} << 8 | rgba[at + 2]));
        const auto count = static_cast<jsize>(pixels.size());
        const jintArray icon = env->ExceptionCheck() ? nullptr : env->NewIntArray(count);
        if (icon != nullptr) {
            env->SetIntArrayRegion(icon, 0, count, pixels.data());
            const jmethodID confirm = env->GetMethodID(env->GetObjectClass(activity), "confirmClose", "([[B[III)I");
            if (confirm != nullptr)
                answer = env->CallIntMethod(activity, confirm, strings, icon, static_cast<jint>(text.icon.width),
                                            static_cast<jint>(close_dialog::GlowColor(rgba)));
        }
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            answer = -1;
        }
        env->PopLocalFrame(nullptr);
    }
    env->DeleteLocalRef(activity);
    if (answer < 0 || answer > 2) throw std::runtime_error("GameActivity could not show the close dialog");
    return static_cast<CloseAnswer>(answer);
}

}  // namespace ogplay::hal::android
