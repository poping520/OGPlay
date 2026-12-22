package org.ogplay.probe;

import android.content.res.AssetManager;

/** JNI entry points of libogbench.so; all calls except pause must run on the GL thread. */
final class BenchNative {
    // Layout of the stats array filled by frame(); mirrors StatIndex in bench_jni.cpp.
    static final int LOOP_FRAME = 1, SHOT = 2, SUBTITLE = 3, STAGES = 4, STAGE_COUNT = 12, DRAWS = 16, GL_CALLS = 17,
            TRIANGLES = 18, UPLOAD_BYTES = 19, LUA_KB = 20, PARTICLE_COUNT = 21, BODIES = 22, PATCHES = 23,
            TITLE = 24, FADE = 25, UNDERRUNS = 26, TARGETS = 27, TARGET_DATA = 28, COUNT = 76;
    static final int LOOP_FRAMES = 2400;
    static final int WORKLOAD_VERSION = 2;
    /** Minimap array: camera x, z, yaw, entity count, then x, z, kind per entity (kMapEntities). */
    static final int MAP_FLOATS = 4 + 3 * 512;

    private static boolean loaded;

    static synchronized void load() {
        if (!loaded) {
            System.loadLibrary("ogbench");
            loaded = true;
        }
    }

    /** Loads the scene once and (re)creates GL objects for the current context; returns an error or null. */
    static native String init(AssetManager assets);
    static native void resize(int width, int height);
    /** Null stats and map advance simulation only. Otherwise returns COUNT stats and MAP_FLOATS map values. */
    static native void frame(int frame, float[] drones, int droneCount, float[] stats, float[] map);
    /** Milliseconds one subsystem takes alone for a fixed amount of work; negative past the last index. */
    static native double suite(int index);
    static native void pause(boolean paused);
}
