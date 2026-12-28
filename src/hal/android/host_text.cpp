#include "ogplay/hal/host_text.h"

#include <SDL3/SDL.h>
#include <array>
#include <bit>
#include <jni.h>
#include <stdexcept>

namespace ogplay::hal {
namespace {

// Bytes, not NewStringUTF: the text may hold characters outside modified UTF-8.
jbyteArray Bytes(JNIEnv* env, const std::string_view text) {
    const auto length = static_cast<jsize>(text.size());
    const jbyteArray bytes = env->NewByteArray(length);
    if (bytes != nullptr) env->SetByteArrayRegion(bytes, 0, length, reinterpret_cast<const jbyte*>(text.data()));
    return bytes;
}

// GameActivity.textMask; false with a Java exception pending or an unexpected answer.
bool Rasterize(JNIEnv* env, const jobject activity, const std::string_view text, const float size,
               const TextWeight weight, const std::string_view language, TextMask& mask) {
    const jbyteArray wording = Bytes(env, text);
    const jbyteArray tag = wording == nullptr ? nullptr : Bytes(env, language);
    if (tag == nullptr) return false;
    const jmethodID method = env->GetMethodID(env->GetObjectClass(activity), "textMask", "([BFI[B)[Ljava/lang/Object;");
    if (method == nullptr) return false;
    const auto answer = static_cast<jobjectArray>(
        env->CallObjectMethod(activity, method, wording, static_cast<jfloat>(size),
                              static_cast<jint>(weight == TextWeight::heavy ? 800 : 600), tag));
    if (env->ExceptionCheck() || answer == nullptr) return false;
    const auto metrics = static_cast<jintArray>(env->GetObjectArrayElement(answer, 0));
    const auto coverage = static_cast<jbyteArray>(env->GetObjectArrayElement(answer, 1));
    std::array<jint, 5> values{};
    if (metrics == nullptr || coverage == nullptr) return false;
    env->GetIntArrayRegion(metrics, 0, static_cast<jsize>(values.size()), values.data());
    if (env->ExceptionCheck()) return false;
    mask.width = static_cast<std::uint32_t>(values[0]);
    mask.height = static_cast<std::uint32_t>(values[1]);
    mask.origin = values[2];
    mask.baseline = values[3];
    mask.advance = std::bit_cast<float>(values[4]);
    mask.coverage.resize(static_cast<std::size_t>(mask.width) * mask.height);
    env->GetByteArrayRegion(coverage, 0, static_cast<jsize>(mask.coverage.size()),
                            reinterpret_cast<jbyte*>(mask.coverage.data()));
    return !env->ExceptionCheck();
}

}  // namespace

TextMask RasterizeHostText(const std::string_view text, const float size, const TextWeight weight,
                           const std::string_view language) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env == nullptr || activity == nullptr) throw std::runtime_error("host text requires the game activity");
    TextMask mask;
    bool done = false;
    if (env->PushLocalFrame(12) == 0) {
        done = Rasterize(env, activity, text, size, weight, language, mask);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        env->PopLocalFrame(nullptr);
    } else {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(activity);
    if (!done) throw std::runtime_error("GameActivity could not set host text");
    return mask;
}

}  // namespace ogplay::hal
