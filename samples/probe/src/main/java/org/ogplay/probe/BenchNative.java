package org.ogplay.probe;

import android.content.res.AssetManager;

/** JNI entry points of libogbench.so; all calls except pause must run on the GL thread. */
final class BenchNative {
    // Layout of the stats array filled by frame(); mirrors StatIndex in bench_jni.cpp.
    static final int FRAME = 0, LOOP_FRAME = 1, SHOT = 2, SUBTITLE = 3, LUA = 4, SIM = 5, ANIM = 6, PARTICLES = 7,
            CULL = 8, WAIT = 9, UPLOAD = 10, SHADOW = 11, REFLECT = 12, MAIN = 13, POST = 14, DRAWS = 15,
            GL_CALLS = 16, TRIANGLES = 17, UPLOAD_BYTES = 18, LUA_KB = 19, VEHICLES = 20, PARTICLE_COUNT = 21,
            TITLE = 22, LETTERBOX = 23, FADE = 24, UNDERRUNS = 25, TARGETS = 26, TARGET_DATA = 27, COUNT = 75;
    static final int LOOP_FRAMES = 1800;
    static final int WORKLOAD_VERSION = 1;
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
    static native String init(AssetManager assets, int adsTexture);
    static native void resize(int width, int height);
    /** Null stats and map advance simulation only. Otherwise returns COUNT stats and MAP_FLOATS map values. */
    static native void frame(int frame, float[] drones, int droneCount, float[] stats, float[] map);
    static native void pause(boolean paused);
}
