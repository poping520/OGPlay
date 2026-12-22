package org.ogplay.probe;

/**
 * Drone swarm around the space elevator, simulated in Java the way Java-engine games run their game logic:
 * boids separation, alignment and cohesion plus an orbit goal. Deterministic per loop.
 */
final class BenchDrones {
    static final int COUNT = 32;
    private static final float CX = 180f, CY = 1050f, CZ = -700f;
    private static final float DT = 1f / 60f;

    private final float[] px = new float[COUNT], py = new float[COUNT], pz = new float[COUNT];
    private final float[] vx = new float[COUNT], vy = new float[COUNT], vz = new float[COUNT];
    private final float[] ax = new float[COUNT], ay = new float[COUNT], az = new float[COUNT];
    private final float[] radius = new float[COUNT], height = new float[COUNT], speed = new float[COUNT];

    BenchDrones() { reset(); }

    void reset() {
        int seed = 0x5eed;
        for (int i = 0; i < COUNT; i++) {
            seed = seed * 1103515245 + 12345;
            float a = ((seed >>> 8) & 0xffff) / 65535f;
            seed = seed * 1103515245 + 12345;
            float b = ((seed >>> 8) & 0xffff) / 65535f;
            float angle = i * 6.2831853f / COUNT;
            radius[i] = 360f + 160f * a;
            height[i] = -160f + 420f * b;
            speed[i] = (0.12f + 0.1f * a) * ((i & 3) == 0 ? -1 : 1);
            px[i] = CX + (float) Math.cos(angle) * radius[i];
            py[i] = CY + height[i];
            pz[i] = CZ + (float) Math.sin(angle) * radius[i];
            vx[i] = vy[i] = vz[i] = 0f;
        }
    }

    /** Advances to the given frame and writes position and velocity per drone into out. */
    void step(int frame, float[] out) {
        if (frame % BenchNative.LOOP_FRAMES == 0) reset();
        float time = (frame % BenchNative.LOOP_FRAMES) * DT;
        for (int i = 0; i < COUNT; i++) {
            float angle = time * speed[i] + i * 6.2831853f / COUNT;
            float tx = CX + (float) Math.cos(angle) * radius[i];
            float ty = CY + height[i] + 12f * (float) Math.sin(time * 0.7f + i);
            float tz = CZ + (float) Math.sin(angle) * radius[i];
            float fx = (tx - px[i]) * 0.6f, fy = (ty - py[i]) * 0.6f, fz = (tz - pz[i]) * 0.6f;
            float sx = 0, sy = 0, sz = 0, alx = 0, aly = 0, alz = 0, cx = 0, cy = 0, cz = 0;
            int neighbours = 0;
            for (int j = 0; j < COUNT; j++) {
                if (j == i) continue;
                float dx = px[i] - px[j], dy = py[i] - py[j], dz = pz[i] - pz[j];
                float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > 8100f) continue;
                neighbours++;
                if (d2 < 100f && d2 > 1e-3f) {
                    float k = 40f / d2;
                    sx += dx * k;
                    sy += dy * k;
                    sz += dz * k;
                }
                alx += vx[j];
                aly += vy[j];
                alz += vz[j];
                cx += px[j];
                cy += py[j];
                cz += pz[j];
            }
            if (neighbours > 0) {
                float inv = 1f / neighbours;
                fx += (alx * inv - vx[i]) * 0.3f + (cx * inv - px[i]) * 0.05f;
                fy += (aly * inv - vy[i]) * 0.3f + (cy * inv - py[i]) * 0.05f;
                fz += (alz * inv - vz[i]) * 0.3f + (cz * inv - pz[i]) * 0.05f;
            }
            ax[i] = fx + sx;
            ay[i] = fy + sy;
            az[i] = fz + sz;
        }
        for (int i = 0; i < COUNT; i++) {
            float nx = vx[i] + ax[i] * DT, ny = vy[i] + ay[i] * DT, nz = vz[i] + az[i] * DT;
            float v2 = nx * nx + ny * ny + nz * nz;
            if (v2 > 6400f) {
                float k = 80f / (float) Math.sqrt(v2);
                nx *= k;
                ny *= k;
                nz *= k;
            }
            vx[i] = nx;
            vy[i] = ny;
            vz[i] = nz;
            px[i] += nx * DT;
            py[i] += ny * DT;
            pz[i] += nz * DT;
            int o = i * 6;
            out[o] = px[i];
            out[o + 1] = py[i];
            out[o + 2] = pz[i];
            out[o + 3] = nx;
            out[o + 4] = ny;
            out[o + 5] = nz;
        }
    }
}
