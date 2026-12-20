// Floating point as games use it, compiled twice like mixed.c. The native build must not contract a * b + c.
// No NaNs, and no operation whose result IEEE 754 leaves open.
#include <stdint.h>

#ifndef GUEST
#define GUEST(name) name
#endif
#undef NOINLINE
#define NOINLINE __attribute__((noinline))

typedef struct {
    float x, y, z;
} Vec3;

typedef struct {
    float m[16];
} Matrix;

static inline uint32_t FloatBits(float value) {
    uint32_t bits;
    __builtin_memcpy(&bits, &value, 4);
    return bits;
}

static inline uint32_t DoubleBits(double value) {
    uint32_t bits[2];
    __builtin_memcpy(bits, &value, 8);
    return bits[0] ^ bits[1];
}

static inline float SmallFloat(uint32_t seed) {
    return (float)(int32_t)(seed >> 16 & 0xFFF) * 0.00048828125f + 0.25f;
}

static NOINLINE void FillFloats(float* p, uint32_t count, uint32_t seed) {
    for (uint32_t i = 0; i < count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        p[i] = SmallFloat(seed);
    }
}

// Every operation waits for the one before it.
uint32_t GUEST(vfp_chain32)(uint32_t n, uint32_t* m) {
    float x = 1.0f, y = 0.5f;
    const float a = SmallFloat(0x12345678), b = SmallFloat(0x9ABCDEF0), c = 0.4375f;
    for (n *= 64; n != 0; --n) {
        x = x * c + b;
        y = y * a;
        y = y - x * c;
        x = x - y;
        x = x * c;
        y = y * c + x;
    }
    m[0] = FloatBits(x);
    return FloatBits(x) ^ FloatBits(y);
}

uint32_t GUEST(vfp_chain64)(uint32_t n, uint32_t* m) {
    double x = 1.0, y = 0.5;
    const double a = SmallFloat(0x12345678), b = SmallFloat(0x9ABCDEF0), c = 0.4375;
    for (n *= 64; n != 0; --n) {
        x = x * c + b;
        y = y * a;
        y = y - x * c;
        x = x - y;
        x = x * c;
        y = y * c + x;
    }
    m[0] = DoubleBits(x);
    return DoubleBits(x) ^ DoubleBits(y);
}

static NOINLINE void Blend(float* d, const float* a, const float* b, uint32_t count, float weight) {
    for (uint32_t i = 0; i < count; ++i)
        d[i] = a[i] * weight + b[i] * (1.0f - weight);
}

// Loads, multiply-accumulates and stores over arrays.
uint32_t GUEST(vfp_arrays)(uint32_t n, uint32_t* m) {
    float* p = (float*)m;
    FillFloats(p, 1024, 7);
    for (uint32_t i = 0; i < n; ++i)
        Blend(p + 512, p, p + 512, 512, 0.125f + (float)(int32_t)(i & 7) * 0.0625f);
    uint32_t sum = 0;
    for (uint32_t i = 512; i < 1024; ++i)
        sum = sum * 31 + FloatBits(p[i]);
    return sum;
}

static NOINLINE void MultiplyMatrix(Matrix* d, const Matrix* a, const Matrix* b) {
    for (int c = 0; c < 4; ++c) {
        const float x = b->m[c * 4], y = b->m[c * 4 + 1], z = b->m[c * 4 + 2], w = b->m[c * 4 + 3];
        for (int r = 0; r < 4; ++r)
            d->m[c * 4 + r] = a->m[r] * x + a->m[4 + r] * y + a->m[8 + r] * z + a->m[12 + r] * w;
    }
}

static NOINLINE void TransformPoint(Vec3* d, const Matrix* a, const Vec3* p) {
    const float x = p->x, y = p->y, z = p->z;
    d->x = a->m[0] * x + a->m[4] * y + a->m[8] * z + a->m[12];
    d->y = a->m[1] * x + a->m[5] * y + a->m[9] * z + a->m[13];
    d->z = a->m[2] * x + a->m[6] * y + a->m[10] * z + a->m[14];
}

// A bone hierarchy and the points it moves.
uint32_t GUEST(vfp_matrix)(uint32_t n, uint32_t* m) {
    Matrix* bones = (Matrix*)m;
    Matrix* world = bones + 16;
    Vec3* points = (Vec3*)(world + 16);
    Vec3* moved = points + 128;
    FillFloats(bones->m, 16 * 16, 3);
    FillFloats(&points->x, 128 * 3, 5);
    for (uint32_t i = 0; i < 256; ++i)
        bones->m[i] *= 0.5f;
    uint32_t sum = 0;
    while (n-- != 0) {
        world[0] = bones[0];
        for (uint32_t i = 1; i < 16; ++i)
            MultiplyMatrix(&world[i], &world[(i - 1) >> 1], &bones[i]);
        for (uint32_t i = 0; i < 128; ++i)
            TransformPoint(&moved[i], &world[i & 15], &points[i]);
        bones[n & 15].m[n & 7] *= 0.96875f;
        sum = sum * 31 + (FloatBits(moved[n & 127].x) ^ FloatBits(moved[127].z));
    }
    return sum;
}

static inline float Dot(const Vec3* a, const Vec3* b) {
    return a->x * b->x + a->y * b->y + a->z * b->z;
}

static NOINLINE float Normalize(Vec3* v) {
    const float length = __builtin_sqrtf(Dot(v, v));
    if (length < 1e-6f) return 0.0f;
    const float scale = 1.0f / length;
    v->x *= scale;
    v->y *= scale;
    v->z *= scale;
    return length;
}

static NOINLINE void Cross(Vec3* d, const Vec3* a, const Vec3* b) {
    const Vec3 r = {a->y * b->z - a->z * b->y, a->z * b->x - a->x * b->z, a->x * b->y - a->y * b->x};
    *d = r;
}

// Frames from directions: cross products, lengths, divisions.
uint32_t GUEST(vfp_vector)(uint32_t n, uint32_t* m) {
    Vec3* v = (Vec3*)m;
    FillFloats(&v->x, 64 * 3, 11);
    uint32_t sum = 0;
    while (n-- != 0) {
        for (uint32_t i = 0; i + 2 < 64; i += 3) {
            Vec3 side, up;
            const float length = Normalize(&v[i]);
            Cross(&side, &v[i], &v[i + 1]);
            Normalize(&side);
            Cross(&up, &side, &v[i]);
            v[i + 1].x = up.x + length * 0.25f;
            v[i + 1].y = up.y - side.x * 0.5f;
            v[i + 1].z = up.z + 0.125f;
        }
        sum += FloatBits(v[n % 21 * 3 + 1].y);
    }
    return sum;
}

static NOINLINE float Clamp1(float value, float low, float high) {
    return value < low ? low : value > high ? high : value;
}

// Distances against limits: comparisons and branches on them.
uint32_t GUEST(vfp_compare)(uint32_t n, uint32_t* m) {
    float* p = (float*)m;
    FillFloats(p, 512, 13);
    uint32_t hits = 0;
    float best = 0.0f;
    while (n-- != 0) {
        float nearest = 100.0f;
        const float center = p[n & 511];
        for (uint32_t i = 0; i < 512; i += 2) {
            const float dx = p[i] - center, dy = p[i + 1] - 1.0f;
            const float distance = dx * dx + dy * dy;
            if (distance > 1.0f) continue;
            if (distance < nearest) {
                nearest = distance;
                hits += i;
            }
            if (dx > 0.0f && dy > 0.0f) ++hits;
        }
        best = Clamp1(best + nearest, 0.0f, 8.0f);
    }
    return hits + FloatBits(best);
}

typedef struct {
    Vec3 position, velocity;
    float life, size;
    uint32_t color, flags;
    int32_t cell;
    uint16_t next, kind;
} Spark;

static NOINLINE void UpdateSpark(Spark* s, const float* heights, double step) {
    const float dt = (float)step;
    s->life -= dt;
    if (s->life <= 0.0f) {
        s->life += 2.0f;
        s->velocity.y = s->velocity.y * 0.5f + 1.5f;
        s->flags = (s->flags << 1) ^ s->color;
    }
    s->velocity.y -= 2.0f * dt;
    s->position.x += s->velocity.x * dt;
    s->position.y += s->velocity.y * dt;
    s->position.z += s->velocity.z * dt;
    const int32_t x = (int32_t)(s->position.x * 4.0f) & 15;
    const int32_t z = (int32_t)(s->position.z * 4.0f) & 15;
    s->cell = z * 16 + x;
    const float ground = heights[s->cell];
    if (s->position.y < ground) {
        s->position.y = ground;
        s->velocity.y = -s->velocity.y * 0.75f;
        s->kind = (uint16_t)(s->kind + 1);
    }
    const uint32_t alpha = (uint32_t)(Clamp1(s->life, 0.0f, 1.0f) * 255.0f);
    s->color = (s->color & 0xFFFFFF) | alpha << 24;
}

// Particles: structures, conversions, table lookups and some double precision between the single.
uint32_t GUEST(vfp_particles)(uint32_t n, uint32_t* m) {
    float* heights = (float*)m;
    Spark* sparks = (Spark*)(m + 256);
    FillFloats(heights, 256, 17);
    for (uint32_t i = 0; i < 128; ++i) {
        FillFloats(&sparks[i].position.x, 8, i);
        sparks[i].color = i * 0x01020304u;
        sparks[i].flags = i;
        sparks[i].kind = 0;
    }
    double clock = 0.0;
    uint32_t sum = 0;
    while (n-- != 0) {
        const double step = 0.015625 + clock * 0.0001;
        for (uint32_t i = 0; i < 128; ++i)
            UpdateSpark(&sparks[i], heights, step);
        clock += step;
        if (clock > 10.0) clock -= 10.0;
        sum = sum * 31 + (sparks[n & 127].color ^ FloatBits(sparks[n & 127].position.y) ^ (uint32_t)sparks[5].cell);
    }
    return sum;
}

// All of the above but the dependency chains.
uint32_t GUEST(vfp_all)(uint32_t n, uint32_t* m) {
    uint32_t sum = 0;
    while (n-- != 0) {
        sum ^= GUEST(vfp_arrays)(4, m);
        sum += GUEST(vfp_matrix)(4, m);
        sum ^= GUEST(vfp_vector)(16, m);
        sum += GUEST(vfp_compare)(8, m);
        sum ^= GUEST(vfp_particles)(6, m);
    }
    return sum;
}
