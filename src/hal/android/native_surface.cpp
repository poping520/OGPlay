#include "ogplay/hal/native_window.h"
#include <jni.h>
#include <atomic>

extern "C" JNIEXPORT void JNICALL Java_org_poping520_ogplay_game_GameActivity_nativeSurfaceWillChange(JNIEnv*, jclass) {
    ogplay::hal::AndroidSurfaceWillChange();
}

extern "C" JNIEXPORT void JNICALL
Java_org_poping520_ogplay_game_GameActivity_nativeSurfaceDidChange(JNIEnv*, jclass, jboolean available) {
    ogplay::hal::AndroidSurfaceDidChange(available);
}

namespace ogplay::hal {
namespace {
std::mutex android_mutex;
std::weak_ptr<NativeWindow> android_window;
std::atomic<std::uint64_t> android_generation{1};
std::atomic<bool> android_available{true};
}  // namespace

void RegisterAndroidNativeWindow(std::weak_ptr<NativeWindow> window) {
    std::scoped_lock lock(android_mutex);
    android_window = std::move(window);
}

void AndroidSurfaceWillChange() {
    android_available.store(false);
    ++android_generation;
    std::shared_ptr<NativeWindow> window;
    {
        std::scoped_lock lock(android_mutex);
        window = android_window.lock();
    }
    if (window) window->Invalidate();
}

void AndroidSurfaceDidChange(bool available) {
    if (available) {
        std::shared_ptr<NativeWindow> window;
        {
            std::scoped_lock lock(android_mutex);
            window = android_window.lock();
        }
        if (window) window->AllowPublication(android_generation.load());
    }
    android_available.store(available);
}

std::uint64_t AndroidSurfaceGeneration() noexcept {
    return android_generation.load();
}

bool AndroidSurfaceAvailable() noexcept {
    return android_available.load();
}

}  // namespace ogplay::hal
