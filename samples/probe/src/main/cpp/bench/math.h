// Small game-math library. Matrices are column-major 4x4 as GL expects; affine transforms are
// also stored as 3x4 (three rows) when sent to the skinning shaders.
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

#if defined(__ARM_NEON__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define BENCH_NEON 1
#endif

namespace bench {

constexpr float kPi = 3.14159265358979f;
constexpr float kTau = 6.28318530718f;

struct Vec3 {
    float x, y, z;
};

struct Vec4 {
    float x, y, z, w;
};

struct Quat {
    float x, y, z, w;
};

inline Vec3 V3(float x, float y, float z) {
    return {x, y, z};
}

inline Vec3 operator+(Vec3 a, Vec3 b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}

inline Vec3 operator-(Vec3 a, Vec3 b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

inline Vec3 operator-(Vec3 a) {
    return {-a.x, -a.y, -a.z};
}

inline Vec3 operator*(Vec3 a, float s) {
    return {a.x * s, a.y * s, a.z * s};
}

inline Vec3 operator*(Vec3 a, Vec3 b) {
    return {a.x * b.x, a.y * b.y, a.z * b.z};
}

inline Vec3& operator+=(Vec3& a, Vec3 b) {
    return a = a + b;
}

inline Vec3& operator-=(Vec3& a, Vec3 b) {
    return a = a - b;
}

inline Vec3& operator*=(Vec3& a, float s) {
    return a = a * s;
}

inline float Dot(Vec3 a, Vec3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

inline float Length(Vec3 a) {
    return sqrtf(Dot(a, a));
}

inline Vec3 Normalize(Vec3 a) {
    float l = Length(a);
    return l > 1e-12f ? a * (1.0f / l) : V3(0, 1, 0);
}

inline Vec3 Lerp(Vec3 a, Vec3 b, float t) {
    return a + (b - a) * t;
}

inline float Lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

inline float Clamp(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float Saturate(float v) {
    return Clamp(v, 0.0f, 1.0f);
}

inline float Smooth(float t) {
    t = Saturate(t);
    return t * t * (3.0f - 2.0f * t);
}

inline Quat QAxis(Vec3 axis, float angle) {
    float s = sinf(angle * 0.5f);
    return {axis.x * s, axis.y * s, axis.z * s, cosf(angle * 0.5f)};
}

inline Quat QMul(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

inline Quat QNormalize(Quat q) {
    float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    float k = l > 0 ? 1.0f / l : 0.0f;
    return {q.x * k, q.y * k, q.z * k, q.w * k};
}

inline Quat QSlerp(Quat a, Quat b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) b = {-b.x, -b.y, -b.z, -b.w}, d = -d;
    if (d > 0.9995f) {
        return QNormalize({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
    }
    float th = acosf(d), s = sinf(th);
    float wa = sinf((1 - t) * th) / s, wb = sinf(t * th) / s;
    return {a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb};
}

// Shortest rotation taking unit vector a onto unit vector b.
inline Quat QFromTo(Vec3 a, Vec3 b) {
    float d = Dot(a, b);
    if (d < -0.9999f) {
        Vec3 axis = fabsf(a.x) < 0.9f ? Cross(a, V3(1, 0, 0)) : Cross(a, V3(0, 1, 0));
        return QAxis(Normalize(axis), kPi);
    }
    Vec3 c = Cross(a, b);
    return QNormalize({c.x, c.y, c.z, 1.0f + d});
}

inline Vec3 QRotate(Quat q, Vec3 v) {
    Vec3 u = V3(q.x, q.y, q.z);
    Vec3 t = Cross(u, v) * 2.0f;
    return v + t * q.w + Cross(u, t);
}

struct Mat4 {
    float m[16];
};

inline Mat4 Identity() {
    Mat4 r = {};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

inline Mat4 Mul(const Mat4& a, const Mat4& b) {
    Mat4 r;
#ifdef BENCH_NEON
    float32x4_t c0 = vld1q_f32(a.m), c1 = vld1q_f32(a.m + 4), c2 = vld1q_f32(a.m + 8), c3 = vld1q_f32(a.m + 12);
    for (int c = 0; c < 4; ++c) {
        float32x4_t v = vmulq_n_f32(c0, b.m[c * 4]);
        v = vmlaq_n_f32(v, c1, b.m[c * 4 + 1]);
        v = vmlaq_n_f32(v, c2, b.m[c * 4 + 2]);
        v = vmlaq_n_f32(v, c3, b.m[c * 4 + 3]);
        vst1q_f32(r.m + c * 4, v);
    }
#else
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row)
            r.m[c * 4 + row] = a.m[row] * b.m[c * 4] + a.m[4 + row] * b.m[c * 4 + 1] + a.m[8 + row] * b.m[c * 4 + 2] +
                               a.m[12 + row] * b.m[c * 4 + 3];
#endif
    return r;
}

inline Vec3 TransformPoint(const Mat4& m, Vec3 p) {
    return {m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z + m.m[12], m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z + m.m[13],
            m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14]};
}

inline Vec3 TransformDir(const Mat4& m, Vec3 p) {
    return {m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z, m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z,
            m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z};
}

inline Vec4 Transform4(const Mat4& m, Vec3 p) {
    return {m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z + m.m[12], m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z + m.m[13],
            m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14],
            m.m[3] * p.x + m.m[7] * p.y + m.m[11] * p.z + m.m[15]};
}

inline Mat4 Translation(Vec3 t) {
    Mat4 r = Identity();
    r.m[12] = t.x, r.m[13] = t.y, r.m[14] = t.z;
    return r;
}

inline Mat4 Compose(Vec3 position, Quat q, Vec3 scale) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z, xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    Mat4 r;
    r.m[0] = (1 - 2 * (yy + zz)) * scale.x, r.m[1] = 2 * (xy + wz) * scale.x, r.m[2] = 2 * (xz - wy) * scale.x;
    r.m[4] = 2 * (xy - wz) * scale.y, r.m[5] = (1 - 2 * (xx + zz)) * scale.y, r.m[6] = 2 * (yz + wx) * scale.y;
    r.m[8] = 2 * (xz + wy) * scale.z, r.m[9] = 2 * (yz - wx) * scale.z, r.m[10] = (1 - 2 * (xx + yy)) * scale.z;
    r.m[3] = r.m[7] = r.m[11] = 0.0f;
    r.m[12] = position.x, r.m[13] = position.y, r.m[14] = position.z, r.m[15] = 1.0f;
    return r;
}

// Basis from forward (+Z) and an up hint.
inline Mat4 Frame(Vec3 position, Vec3 forward, Vec3 up, float scale = 1.0f) {
    Vec3 z = Normalize(forward);
    Vec3 x = Normalize(Cross(up, z));
    Vec3 y = Cross(z, x);
    Mat4 r;
    r.m[0] = x.x * scale, r.m[1] = x.y * scale, r.m[2] = x.z * scale, r.m[3] = 0;
    r.m[4] = y.x * scale, r.m[5] = y.y * scale, r.m[6] = y.z * scale, r.m[7] = 0;
    r.m[8] = z.x * scale, r.m[9] = z.y * scale, r.m[10] = z.z * scale, r.m[11] = 0;
    r.m[12] = position.x, r.m[13] = position.y, r.m[14] = position.z, r.m[15] = 1;
    return r;
}

inline Mat4 Perspective(float fovy, float aspect, float near_z, float far_z) {
    float f = 1.0f / tanf(fovy * 0.5f);
    Mat4 r = {};
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = (far_z + near_z) / (near_z - far_z);
    r.m[11] = -1.0f;
    r.m[14] = 2.0f * far_z * near_z / (near_z - far_z);
    return r;
}

inline Mat4 LookAt(Vec3 eye, Vec3 at, Vec3 up) {
    Vec3 f = Normalize(at - eye);
    Vec3 s = Normalize(Cross(f, up));
    Vec3 u = Cross(s, f);
    Mat4 r;
    r.m[0] = s.x, r.m[4] = s.y, r.m[8] = s.z, r.m[12] = -Dot(s, eye);
    r.m[1] = u.x, r.m[5] = u.y, r.m[9] = u.z, r.m[13] = -Dot(u, eye);
    r.m[2] = -f.x, r.m[6] = -f.y, r.m[10] = -f.z, r.m[14] = Dot(f, eye);
    r.m[3] = 0, r.m[7] = 0, r.m[11] = 0, r.m[15] = 1;
    return r;
}

// Rigid inverse (rotation + translation only).
inline Mat4 RigidInverse(const Mat4& a) {
    Mat4 r = Identity();
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r.m[i * 4 + j] = a.m[j * 4 + i];
    Vec3 t = V3(a.m[12], a.m[13], a.m[14]);
    r.m[12] = -(r.m[0] * t.x + r.m[4] * t.y + r.m[8] * t.z);
    r.m[13] = -(r.m[1] * t.x + r.m[5] * t.y + r.m[9] * t.z);
    r.m[14] = -(r.m[2] * t.x + r.m[6] * t.y + r.m[10] * t.z);
    return r;
}

inline Mat4 Inverse(const Mat4& a) {
    const float* m = a.m;
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
             m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
             m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
             m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
              m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
             m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
             m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
             m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
              m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
             m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
             m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
              m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
              m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
             m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
             m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
              m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] -
              m[8] * m[2] * m[5];
    float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    Mat4 r;
    float k = fabsf(det) > 1e-20f ? 1.0f / det : 0.0f;
    for (int i = 0; i < 16; ++i)
        r.m[i] = inv[i] * k;
    return r;
}

// Rows of the upper 3x4 of an affine matrix, as vec4 uniforms.
inline void ToRows(const Mat4& m, float* out) {
    for (int row = 0; row < 3; ++row) {
        out[row * 4 + 0] = m.m[row];
        out[row * 4 + 1] = m.m[4 + row];
        out[row * 4 + 2] = m.m[8 + row];
        out[row * 4 + 3] = m.m[12 + row];
    }
}

// Oblique near plane (Lengyel) so a mirrored camera clips at the reflection plane.
inline void ObliqueClip(Mat4& projection, Vec4 plane_view) {
    Vec4 q;
    q.x = ((plane_view.x > 0) - (plane_view.x < 0) + projection.m[8]) / projection.m[0];
    q.y = ((plane_view.y > 0) - (plane_view.y < 0) + projection.m[9]) / projection.m[5];
    q.z = -1.0f;
    q.w = (1.0f + projection.m[10]) / projection.m[14];
    float d = 2.0f / (plane_view.x * q.x + plane_view.y * q.y + plane_view.z * q.z + plane_view.w * q.w);
    projection.m[2] = plane_view.x * d;
    projection.m[6] = plane_view.y * d;
    projection.m[10] = plane_view.z * d + 1.0f;
    projection.m[14] = plane_view.w * d;
}

struct Frustum {
    Vec4 planes[6];
};

inline Frustum FrustumFrom(const Mat4& vp) {
    const float* m = vp.m;
    Frustum f;
    auto row = [&](int r) { return Vec4{m[r], m[4 + r], m[8 + r], m[12 + r]}; };
    Vec4 r0 = row(0), r1 = row(1), r2 = row(2), r3 = row(3);
    Vec4 p[6] = {
        {r3.x + r0.x, r3.y + r0.y, r3.z + r0.z, r3.w + r0.w}, {r3.x - r0.x, r3.y - r0.y, r3.z - r0.z, r3.w - r0.w},
        {r3.x + r1.x, r3.y + r1.y, r3.z + r1.z, r3.w + r1.w}, {r3.x - r1.x, r3.y - r1.y, r3.z - r1.z, r3.w - r1.w},
        {r3.x + r2.x, r3.y + r2.y, r3.z + r2.z, r3.w + r2.w}, {r3.x - r2.x, r3.y - r2.y, r3.z - r2.z, r3.w - r2.w}};
    for (int i = 0; i < 6; ++i) {
        float l = sqrtf(p[i].x * p[i].x + p[i].y * p[i].y + p[i].z * p[i].z);
        f.planes[i] = {p[i].x / l, p[i].y / l, p[i].z / l, p[i].w / l};
    }
    return f;
}

inline bool SphereVisible(const Frustum& f, Vec3 c, float r) {
    for (int i = 0; i < 6; ++i) {
        const Vec4& p = f.planes[i];
        if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r) return false;
    }
    return true;
}

inline bool BoxVisible(const Frustum& f, Vec3 lo, Vec3 hi) {
    for (int i = 0; i < 6; ++i) {
        const Vec4& p = f.planes[i];
        Vec3 v = V3(p.x >= 0 ? hi.x : lo.x, p.y >= 0 ? hi.y : lo.y, p.z >= 0 ? hi.z : lo.z);
        if (p.x * v.x + p.y * v.y + p.z * v.z + p.w < 0) return false;
    }
    return true;
}

// Deterministic xorshift RNG.
struct Rng {
    uint32_t s;

    explicit Rng(uint32_t seed = 1) : s(seed ? seed : 1) {}

    uint32_t Next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }

    float Unit() { return (float)(Next() >> 8) * (1.0f / 16777216.0f); }

    float Range(float lo, float hi) { return lo + (hi - lo) * Unit(); }

    int Int(int n) { return (int)(Next() % (uint32_t)n); }

    Vec3 Direction() {
        float z = Range(-1, 1), a = Range(0, kTau), r = sqrtf(1 - z * z);
        return V3(r * cosf(a), r * sinf(a), z);
    }
};

inline uint32_t Hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

}  // namespace bench
