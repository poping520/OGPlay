package org.ogplay.probe;

/** JNI entry points of libogbench.so; all calls must run on the GL thread. */
final class BenchNative {
    private static boolean loaded;

    static synchronized void load() {
        if (!loaded) {
            System.loadLibrary("ogbench");
            loaded = true;
        }
    }

    /** Builds the scene once and (re)creates GL objects for the current context; returns an error or null. */
    static native String init();
    static native void resize(int width, int height);
    /** state: eye xyz, target xyz, 2 unused, then per ship position xyz and velocity xyz. */
    static native void frame(int frame, float[] state, int ships, int hudTexture, int hudWidth, int hudHeight);
}
