// JNI entry points and the game/render hand-off: each frame the GLSurfaceView thread hands the
// simulation to the native game thread, waits for its render packet and then submits it.
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <jni.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#include <string>

#include "audio.h"
#include "renderer.h"
#include "sim.h"

namespace bench {

void LogError(const char* message) {
    __android_log_write(ANDROID_LOG_ERROR, "OGBench", message);
}

namespace {

enum StatIndex {
    kStatFrame,
    kStatLoopFrame,
    kStatShot,
    kStatSubtitle,
    kStatStages,  // Six simulation stages in Stage order.
    kStatWait = kStatStages + kStageCount,
    kStatPasses,  // Five GL passes in PassTime order.
    kStatDraws = kStatPasses + kPassCount,
    kStatGlCalls,
    kStatTriangles,
    kStatUploadBytes,
    kStatLuaKb,
    kStatParticleCount,
    kStatBodies,
    kStatPatches,
    kStatTitle,
    kStatFade,
    kStatUnderruns,
    kStatTargets,
    kStatTargetData,
    kStatCount = kStatTargetData + 48
};

double NowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

struct Engine {
    bool loaded = false, gl_ready = false;
    std::string error;
    Pack pack;
    World world;
    Simulation sim;
    Renderer renderer;
    Audio audio;
    bool audio_ok = false;
    Packet packets[2];
    int width = 1, height = 1;

    pthread_t thread;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
    int requested = -1, done = -1;
    bool quit = false;
    float drones[kJavaDrones * 6];
    int drone_count = 0;
    float aspect = 16.0f / 9.0f;

    static void* Main(void* raw) {
        Engine* e = static_cast<Engine*>(raw);
        float drones_copy[kJavaDrones * 6];
        pthread_mutex_lock(&e->mutex);
        for (;;) {
            while (!e->quit && e->requested == e->done)
                pthread_cond_wait(&e->cond, &e->mutex);
            if (e->quit) break;
            int frame = e->requested;
            int count = e->drone_count;
            float aspect_copy = e->aspect;
            memcpy(drones_copy, e->drones, sizeof(float) * 6 * (size_t)count);
            pthread_mutex_unlock(&e->mutex);
            e->sim.Step(frame, drones_copy, count, aspect_copy, e->packets[frame & 1]);
            pthread_mutex_lock(&e->mutex);
            e->done = frame;
            pthread_cond_broadcast(&e->cond);
        }
        pthread_mutex_unlock(&e->mutex);
        return nullptr;
    }

    void Request(int frame, const float* input, int count) {
        pthread_mutex_lock(&mutex);
        drone_count = count < 0 ? 0 : (count > kJavaDrones ? kJavaDrones : count);
        if (input) memcpy(drones, input, sizeof(float) * 6 * (size_t)drone_count);
        aspect = (float)width / (float)height;
        requested = frame;
        pthread_cond_broadcast(&cond);
        pthread_mutex_unlock(&mutex);
    }

    void Wait(int frame) {
        pthread_mutex_lock(&mutex);
        while (done != frame)
            pthread_cond_wait(&cond, &mutex);
        pthread_mutex_unlock(&mutex);
    }
};

Engine* g_engine = nullptr;

}  // namespace
}  // namespace bench

using bench::Engine;

extern "C" JNIEXPORT jstring JNICALL Java_org_ogplay_probe_BenchNative_init(JNIEnv* env, jclass, jobject assets) {
    if (!bench::g_engine) bench::g_engine = new Engine();
    Engine* e = bench::g_engine;
    AAssetManager* manager = AAssetManager_fromJava(env, assets);
    if (!e->loaded) {
        if (!e->pack.Load(manager, e->error)) return env->NewStringUTF(e->error.c_str());
        if (!e->world.Build(e->pack, e->error)) return env->NewStringUTF(e->error.c_str());
        std::string audio_error;
        e->audio_ok = e->audio.Start(audio_error);
        if (!e->audio_ok) __android_log_print(ANDROID_LOG_WARN, "OGBench", "%s", audio_error.c_str());
        if (!e->sim.Init(manager, &e->pack, &e->world, e->audio_ok ? &e->audio : nullptr, e->error))
            return env->NewStringUTF(e->error.c_str());
        pthread_create(&e->thread, nullptr, &Engine::Main, e);
        e->loaded = true;
    }
    if (!e->renderer.Init(manager, &e->pack, &e->world, e->error)) {
        __android_log_print(ANDROID_LOG_ERROR, "OGBench", "%s", e->error.c_str());
        return env->NewStringUTF(e->error.c_str());
    }
    e->gl_ready = true;
    return nullptr;
}

extern "C" JNIEXPORT void JNICALL Java_org_ogplay_probe_BenchNative_resize(JNIEnv*, jclass, jint width, jint height) {
    Engine* e = bench::g_engine;
    if (!e) return;
    e->width = width > 0 ? width : 1;
    e->height = height > 0 ? height : 1;
    e->renderer.Resize(e->width, e->height);
}

extern "C" JNIEXPORT void JNICALL Java_org_ogplay_probe_BenchNative_frame(JNIEnv* env, jclass, jint frame,
                                                                          jfloatArray drones, jint drone_count,
                                                                          jfloatArray stats, jfloatArray map) {
    using namespace bench;
    Engine* e = g_engine;
    if (!e || !e->gl_ready) return;
    float input[kJavaDrones * 6];
    int count = drone_count < 0 ? 0 : (drone_count > kJavaDrones ? kJavaDrones : drone_count);
    env->GetFloatArrayRegion(drones, 0, count * 6, input);
    if (env->ExceptionCheck()) return;
    // The game thread simulates this frame while the GL thread waits, so every layer adds to the
    // frame time and an optimisation of any of them raises the frame rate.
    double t0 = NowMs();
    e->Request(frame, input, count);
    e->Wait(frame);
    if (!stats) return;  // Preview seek: advance the entire simulation, including the previous camera.
    double wait_ms = NowMs() - t0;
    const Packet& packet = e->packets[frame & 1];
    e->renderer.Render(packet);

    float out[kStatCount] = {};
    out[kStatFrame] = (float)packet.frame;
    out[kStatLoopFrame] = (float)packet.loop_frame;
    out[kStatShot] = (float)packet.shot;
    out[kStatSubtitle] = (float)packet.subtitle;
    for (int i = 0; i < kStageCount; ++i)
        out[kStatStages + i] = packet.stage_ms[i];
    out[kStatWait] = (float)wait_ms;
    for (int i = 0; i < kPassCount; ++i)
        out[kStatPasses + i] = e->renderer.pass_ms[i];
    out[kStatDraws] = (float)e->renderer.counters.draws;
    out[kStatGlCalls] = (float)e->renderer.counters.gl_calls;
    out[kStatTriangles] = (float)e->renderer.counters.triangles;
    out[kStatUploadBytes] = (float)e->renderer.counters.upload_bytes;
    out[kStatLuaKb] = (float)packet.lua_kb;
    out[kStatParticleCount] = (float)packet.particles;
    out[kStatBodies] = (float)packet.bodies;
    out[kStatPatches] = (float)packet.patches;
    out[kStatTitle] = packet.post[kTitle];
    out[kStatFade] = packet.post[kFade];
    out[kStatUnderruns] = e->audio_ok ? (float)e->audio.Underruns() : -1.0f;
    out[kStatTargets] = (float)packet.target_count;
    for (int i = 0; i < packet.target_count * 4; ++i)
        out[kStatTargetData + i] = packet.targets[i];
    jsize length = env->GetArrayLength(stats);
    env->SetFloatArrayRegion(stats, 0, length < kStatCount ? length : kStatCount, out);
    jsize map_length = env->GetArrayLength(map), map_size = (jsize)packet.map.size();
    env->SetFloatArrayRegion(map, 0, map_length < map_size ? map_length : map_size, packet.map.data());
}

extern "C" JNIEXPORT void JNICALL Java_org_ogplay_probe_BenchNative_pause(JNIEnv*, jclass, jboolean paused) {
    Engine* e = bench::g_engine;
    if (e && e->audio_ok) e->audio.Pause(paused == JNI_TRUE);
    if (e && paused == JNI_TRUE) e->gl_ready = false;
}

// Runs one subsystem alone and returns its milliseconds. The game thread is idle between frames, so the
// caller's thread may use the simulation; the loop restarts afterwards.
extern "C" JNIEXPORT jdouble JNICALL Java_org_ogplay_probe_BenchNative_suite(JNIEnv*, jclass, jint index) {
    Engine* e = bench::g_engine;
    return e && e->loaded ? e->sim.RunSuite(index) : -1;
}
