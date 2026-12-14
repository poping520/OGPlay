// Comprehensive GLES 2.0 benchmark scene. Every frame does the same amount of guest CPU work,
// GL calls and buffer uploads; animation advances by frame index, never by wall-clock time.

#include <GLES2/gl2.h>
#include <android/log.h>
#include <jni.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TAU 6.28318530718f

// Workload sizes. Tune these together; each one loads a different part of the stack.
#define ASTEROIDS 5600  // One draw call each with per-object matrices computed on the CPU.
#define ROCK_VARIANTS 8
#define ROCK_STACKS 7  // Low-poly, flat-shaded rocks.
#define ROCK_SLICES 10
#define STARS 2600
#define MAX_SHIPS 160  // Positions come from the Java flocking step.
#define KNOT_U 1360    // CPU-deformed mesh rebuilt and uploaded every frame.
#define KNOT_V 48
#define PARTICLES 200000  // CPU particle system streamed as points.
#define PLASMA 512        // Dynamic texture regenerated every frame.
#define SKY_W 512
#define SKY_H 256
#define PLANET_W 256
#define PLANET_H 128
#define SPHERE_STACKS 24
#define SPHERE_SLICES 48

#define ROCK_GRID ((ROCK_STACKS + 1) * (ROCK_SLICES + 1))
#define ROCK_VERTS (ROCK_STACKS * ROCK_SLICES * 6)
#define KNOT_VERTS (KNOT_U * KNOT_V)
#define KNOT_INDICES (KNOT_U * KNOT_V * 6)
#define SPHERE_VERTS ((SPHERE_STACKS + 1) * (SPHERE_SLICES + 1))
#define SPHERE_INDICES (SPHERE_STACKS * SPHERE_SLICES * 6)
#define SHIP_TRIS 11
_Static_assert(KNOT_VERTS <= 65536 && SPHERE_VERTS <= 65536, "16-bit indices");

enum { ATTR_POS = 0, ATTR_NRM = 1, ATTR_UV = 2, ATTR_COL = 3 };

typedef struct {
    float x, y, z;
} vec3;

static vec3 v3(float x, float y, float z) {
    vec3 r = {x, y, z};
    return r;
}

static vec3 add(vec3 a, vec3 b) {
    return v3(a.x + b.x, a.y + b.y, a.z + b.z);
}

static vec3 sub(vec3 a, vec3 b) {
    return v3(a.x - b.x, a.y - b.y, a.z - b.z);
}

static vec3 mul(vec3 a, float s) {
    return v3(a.x * s, a.y * s, a.z * s);
}

static float dot(vec3 a, vec3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

static vec3 cross(vec3 a, vec3 b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

static vec3 normalize(vec3 a) {
    float length = sqrtf(dot(a, a));
    return length > 1e-12f ? mul(a, 1.0f / length) : a;
}

// Column-major 4x4 matrices, as glUniformMatrix4fv expects without transposition.
static void mat_mul(float* out, const float* a, const float* b) {
    float r[16];
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r[c * 4 + row] =
                a[row] * b[c * 4] + a[4 + row] * b[c * 4 + 1] + a[8 + row] * b[c * 4 + 2] + a[12 + row] * b[c * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void mat_perspective(float* m, float fovy, float aspect, float near, float far) {
    float f = 1.0f / tanf(fovy * 0.5f);
    memset(m, 0, 16 * sizeof(float));
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (far + near) / (near - far);
    m[11] = -1.0f;
    m[14] = 2.0f * far * near / (near - far);
}

static void mat_look_at(float* m, vec3 eye, vec3 at, vec3 up) {
    vec3 f = normalize(sub(at, eye));
    vec3 s = normalize(cross(f, up));
    vec3 u = cross(s, f);
    m[0] = s.x, m[4] = s.y, m[8] = s.z, m[12] = -dot(s, eye);
    m[1] = u.x, m[5] = u.y, m[9] = u.z, m[13] = -dot(u, eye);
    m[2] = -f.x, m[6] = -f.y, m[10] = -f.z, m[14] = dot(f, eye);
    m[3] = 0.0f, m[7] = 0.0f, m[11] = 0.0f, m[15] = 1.0f;
}

static void mat_basis(float* m, vec3 x, vec3 y, vec3 z, vec3 scale, vec3 position) {
    m[0] = x.x * scale.x, m[1] = x.y * scale.x, m[2] = x.z * scale.x, m[3] = 0.0f;
    m[4] = y.x * scale.y, m[5] = y.y * scale.y, m[6] = y.z * scale.y, m[7] = 0.0f;
    m[8] = z.x * scale.z, m[9] = z.y * scale.z, m[10] = z.z * scale.z, m[11] = 0.0f;
    m[12] = position.x, m[13] = position.y, m[14] = position.z, m[15] = 1.0f;
}

// translate(position) * rotate(axis, angle) * scale(scale); axis must be unit length.
static void mat_model(float* m, vec3 position, vec3 axis, float angle, vec3 scale) {
    float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
    float x = axis.x, y = axis.y, z = axis.z;
    mat_basis(m, v3(t * x * x + c, t * x * y + s * z, t * x * z - s * y),
              v3(t * x * y - s * z, t * y * y + c, t * y * z + s * x),
              v3(t * x * z + s * y, t * y * z - s * x, t * z * z + c), scale, position);
}

static uint32_t rng_state;

static uint32_t rng_next(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static float rng_unit(void) {
    return (float)(rng_next() >> 8) * (1.0f / 16777216.0f);
}

static float rng_range(float low, float high) {
    return low + (high - low) * rng_unit();
}

static vec3 rng_direction(void) {
    float z = rng_range(-1.0f, 1.0f), angle = rng_range(0.0f, TAU), r = sqrtf(1.0f - z * z);
    return v3(r * cosf(angle), r * sinf(angle), z);
}

// Smooth value noise on a periodic lattice, used for the static textures.
static float lattice[256];

static float noise2(float x, float y, int period) {
    int xi = (int)floorf(x), yi = (int)floorf(y);
    float fx = x - (float)xi, fy = y - (float)yi;
    fx = fx * fx * (3.0f - 2.0f * fx);
    fy = fy * fy * (3.0f - 2.0f * fy);
    int x0 = ((xi % period) + period) % period, y0 = ((yi % period) + period) % period;
    int x1 = (x0 + 1) % period, y1 = (y0 + 1) % period;
#define CORNER(a, b) lattice[((a) * 37 + (b) * 101 + (a) * (b) * 13) & 255]
    float top = CORNER(x0, y0) + (CORNER(x1, y0) - CORNER(x0, y0)) * fx;
    float bottom = CORNER(x0, y1) + (CORNER(x1, y1) - CORNER(x0, y1)) * fx;
#undef CORNER
    return top + (bottom - top) * fy;
}

static float fbm(float x, float y, int period) {
    float sum = 0.0f, amplitude = 0.5f;
    for (int octave = 0; octave < 4; ++octave) {
        sum += noise2(x, y, period) * amplitude;
        x *= 2.0f, y *= 2.0f, period *= 2, amplitude *= 0.5f;
    }
    return sum;
}

static const char kLitVertex[] = "attribute vec3 a_pos;\n"
                                 "attribute vec3 a_nrm;\n"
                                 "#ifdef UV\n"
                                 "attribute vec2 a_uv;\n"
                                 "varying vec2 v_uv;\n"
                                 "#endif\n"
                                 "uniform mat4 u_mvp;\n"
                                 "uniform mat4 u_model;\n"
                                 "varying vec3 v_nrm;\n"
                                 "varying vec3 v_wpos;\n"
                                 "void main() {\n"
                                 "  v_wpos = (u_model * vec4(a_pos, 1.0)).xyz;\n"
                                 "  v_nrm = mat3(u_model[0].xyz, u_model[1].xyz, u_model[2].xyz) * a_nrm;\n"
                                 "#ifdef UV\n"
                                 "  v_uv = a_uv;\n"
                                 "#endif\n"
                                 "  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
                                 "}\n";

static const char kLitFragment[] =
    "precision mediump float;\n"
    "uniform vec4 u_color;\n"
    "uniform vec3 u_light;\n"
    "uniform vec3 u_eye;\n"
    "uniform vec3 u_fog;\n"
    "varying vec3 v_nrm;\n"
    "varying vec3 v_wpos;\n"
    "#if defined(UV) || defined(WORLDTEX)\n"
    "uniform sampler2D u_tex;\n"
    "#endif\n"
    "#ifdef UV\n"
    "varying vec2 v_uv;\n"
    "#endif\n"
    "void main() {\n"
    "  vec3 n = normalize(v_nrm);\n"
    "  vec3 v = normalize(u_eye - v_wpos);\n"
    "  vec3 base = u_color.rgb;\n"
    "#ifdef UV\n"
    "  base *= texture2D(u_tex, v_uv).rgb;\n"
    "#endif\n"
    "  float diffuse = max(dot(n, u_light), 0.0);\n"
    "  float specular = pow(max(dot(n, normalize(u_light + v)), 0.0), 32.0);\n"
    "  float rim = pow(1.0 - max(dot(n, v), 0.0), 3.0);\n"
    "  float sky = 0.5 + 0.5 * n.y;\n"
    "  vec3 ambient = mix(vec3(0.16, 0.13, 0.2), vec3(0.3, 0.32, 0.4), sky);\n"
    "  vec3 c = base * (ambient + vec3(1.0, 0.95, 0.85) * 0.85 * diffuse) + vec3(0.45) * specular +\n"
    "      vec3(0.3, 0.25, 0.45) * rim * 0.6;\n"
    "  vec3 toCenter = -v_wpos;\n"
    "  float glow = max(dot(n, normalize(toCenter)), 0.0) / (1.0 + dot(toCenter, toCenter) * 0.012);\n"
    "  c += base * vec3(0.95, 0.45, 1.0) * glow;\n"
    "#ifdef WORLDTEX\n"
    "  c += texture2D(u_tex, v_wpos.xy * 0.22 + v_wpos.zx * 0.13).rgb * u_color.a;\n"
    "#else\n"
    "  c += base * u_color.a;\n"
    "#endif\n"
    "#ifdef UV\n"
    "  float fog = 1.0;\n"
    "#else\n"
    "  float fog = clamp(exp(-length(u_eye - v_wpos) * 0.007), 0.0, 1.0);\n"
    "#endif\n"
    "  gl_FragColor = vec4(mix(u_fog, c, fog), 1.0);\n"
    "}\n";

static const char kSkyVertex[] = "attribute vec3 a_pos;\n"
                                 "attribute vec2 a_uv;\n"
                                 "uniform mat4 u_mvp;\n"
                                 "varying vec2 v_uv;\n"
                                 "void main() { v_uv = a_uv; gl_Position = u_mvp * vec4(a_pos, 1.0); }\n";

static const char kTextureFragment[] = "precision mediump float;\n"
                                       "uniform sampler2D u_tex;\n"
                                       "varying vec2 v_uv;\n"
                                       "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";

static const char kParticleVertex[] = "attribute vec4 a_pos;\n"
                                      "attribute vec4 a_col;\n"
                                      "uniform mat4 u_mvp;\n"
                                      "uniform float u_scale;\n"
                                      "varying vec4 v_col;\n"
                                      "void main() {\n"
                                      "  gl_Position = u_mvp * vec4(a_pos.xyz, 1.0);\n"
                                      "  gl_PointSize = clamp(a_pos.w * u_scale / gl_Position.w, 1.0, 64.0);\n"
                                      "  v_col = a_col;\n"
                                      "}\n";

static const char kParticleFragment[] = "precision mediump float;\n"
                                        "varying vec4 v_col;\n"
                                        "void main() {\n"
                                        "  vec2 p = gl_PointCoord * 2.0 - 1.0;\n"
                                        "  gl_FragColor = v_col * max(0.0, 1.0 - dot(p, p));\n"
                                        "}\n";

static const char kHudVertex[] = "attribute vec2 a_pos;\n"
                                 "attribute vec2 a_uv;\n"
                                 "varying vec2 v_uv;\n"
                                 "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";

typedef struct {
    GLuint id;
    GLint mvp, model, color, light, eye, fog, tex, scale;
} Program;

typedef struct {
    vec3 axis;
    float spin, spin_speed;
    float orbit_radius, orbit_angle, orbit_speed, height;
    float scale;
    vec3 color;
    float emissive;
    int variant;
} Asteroid;

typedef struct {
    float x, y, z, size;
    uint8_t r, g, b, a;
} ParticleVertex;

typedef struct {
    vec3 position, velocity;
    float age, life;
} Particle;

static struct {
    Program lit, planet, knot, sky, particle, hud;
    GLuint rock_vbo, star_vbo, ship_vbo, knot_vbo, knot_ibo, sphere_vbo, sphere_ibo, particle_vbo, hud_vbo;
    GLuint sky_texture, planet_texture, plasma_texture;
    int width, height;
    char error[1024];
} gl;

static struct {
    int ready;
    float rock_vertices[ROCK_VARIANTS][ROCK_VERTS][6];
    ParticleVertex stars[STARS];
    float ship_vertices[SHIP_TRIS * 3][6];
    float sphere_vertices[SPHERE_VERTS][8];
    uint16_t sphere_indices[SPHERE_INDICES];
    uint16_t knot_indices[KNOT_INDICES];
    uint32_t sky_pixels[SKY_W * SKY_H];
    uint32_t planet_pixels[PLANET_W * PLANET_H];
    uint8_t plasma_distance[PLASMA * PLASMA];
    uint8_t sine[256];
    uint32_t palette[256];
    Asteroid asteroids[ASTEROIDS];
    Particle particles[PARTICLES];
} scene;

static struct {
    float knot_vertices[KNOT_VERTS][6];
    vec3 ring_center[KNOT_U], ring_x[KNOT_U], ring_y[KNOT_U];
    float cos_v[KNOT_V], sin_v[KNOT_V];
    ParticleVertex particle_vertices[PARTICLES];
    uint32_t plasma_pixels[PLASMA * PLASMA];
    float ships[8 + MAX_SHIPS * 6];
} frame_data;

static uint32_t rgba(float r, float g, float b) {
    int ri = (int)(fminf(fmaxf(r, 0.0f), 1.0f) * 255.0f + 0.5f);
    int gi = (int)(fminf(fmaxf(g, 0.0f), 1.0f) * 255.0f + 0.5f);
    int bi = (int)(fminf(fmaxf(b, 0.0f), 1.0f) * 255.0f + 0.5f);
    return (uint32_t)ri | ((uint32_t)gi << 8) | ((uint32_t)bi << 16) | 0xff000000u;  // Little-endian RGBA bytes.
}

// --- Static scene generation -------------------------------------------------------------

static float rock_radius(vec3 d, const float* terms) {
    float r = 1.0f;
    for (int i = 0; i < 6; ++i, terms += 6) {
        r += terms[0] * sinf(terms[1] * (d.x * terms[2] + d.y * terms[3] + d.z * terms[4]) + terms[5]);
    }
    return r;
}

// Planetary-ring palette: warm sand inside, pale middle, icy blue and lavender outside.
static vec3 ring_color(float radius) {
    static const float stops[5][3] = {
        {1.0f, 0.7f, 0.4f}, {0.98f, 0.86f, 0.66f}, {0.86f, 0.88f, 0.92f}, {0.5f, 0.78f, 1.0f}, {0.72f, 0.6f, 1.0f}};
    float t = fminf(fmaxf((radius - 6.5f) / 20.5f, 0.0f), 0.999f) * 4.0f;
    int band = (int)t;
    float k = t - (float)band;
    vec3 a = v3(stops[band][0], stops[band][1], stops[band][2]);
    vec3 b = v3(stops[band + 1][0], stops[band + 1][1], stops[band + 1][2]);
    return mul(add(mul(a, 1.0f - k), mul(b, k)), 0.85f + 0.15f * sinf(radius * 4.7f));
}

static void build_rocks(void) {
    static vec3 grid[ROCK_GRID];
    for (int variant = 0; variant < ROCK_VARIANTS; ++variant) {
        float terms[36];
        for (int i = 0; i < 6; ++i) {
            vec3 direction = rng_direction();
            terms[i * 6] = rng_range(0.06f, 0.14f) / (float)(i + 1) * 2.0f;
            terms[i * 6 + 1] = 1.2f + (float)i * 1.3f;
            terms[i * 6 + 2] = direction.x, terms[i * 6 + 3] = direction.y, terms[i * 6 + 4] = direction.z;
            terms[i * 6 + 5] = rng_range(0.0f, TAU);
        }
        vec3 squash = v3(rng_range(0.8f, 1.15f), rng_range(0.7f, 0.95f), rng_range(0.85f, 1.2f));
        for (int stack = 0; stack <= ROCK_STACKS; ++stack) {
            float phi = (float)stack / ROCK_STACKS * (TAU * 0.5f);
            for (int slice = 0; slice <= ROCK_SLICES; ++slice) {
                float theta = (float)slice / ROCK_SLICES * TAU;
                vec3 d = v3(sinf(phi) * cosf(theta), cosf(phi), sinf(phi) * sinf(theta));
                vec3 p = mul(d, rock_radius(d, terms));
                grid[stack * (ROCK_SLICES + 1) + slice] = v3(p.x * squash.x, p.y * squash.y, p.z * squash.z);
            }
        }
        // One face normal per triangle gives the faceted low-poly look.
        float (*out)[6] = scene.rock_vertices[variant];
        for (int stack = 0; stack < ROCK_STACKS; ++stack) {
            for (int slice = 0; slice < ROCK_SLICES; ++slice) {
                int a = stack * (ROCK_SLICES + 1) + slice, b = a + ROCK_SLICES + 1;
                const int corners[6] = {a, b, a + 1, a + 1, b, b + 1};
                for (int t = 0; t < 2; ++t) {
                    vec3 p0 = grid[corners[t * 3]], p1 = grid[corners[t * 3 + 1]], p2 = grid[corners[t * 3 + 2]];
                    vec3 n = normalize(cross(sub(p2, p0), sub(p1, p0)));
                    if (dot(n, add(add(p0, p1), p2)) < 0.0f) n = mul(n, -1.0f);
                    for (int k = 0; k < 3; ++k, ++out) {
                        vec3 q = grid[corners[t * 3 + k]];
                        (*out)[0] = q.x, (*out)[1] = q.y, (*out)[2] = q.z;
                        (*out)[3] = n.x, (*out)[4] = n.y, (*out)[5] = n.z;
                    }
                }
            }
        }
    }
    for (int i = 0; i < ASTEROIDS; ++i) {
        Asteroid* rock = &scene.asteroids[i];
        rock->axis = rng_direction();
        rock->spin = rng_range(0.0f, TAU);
        rock->spin_speed = rng_range(-0.03f, 0.03f);
        // Uniform area density with two empty divisions, like a planetary ring.
        float radius;
        do {
            radius = sqrtf(rng_range(6.5f * 6.5f, 27.0f * 27.0f));
        } while ((radius > 11.6f && radius < 12.7f) || (radius > 18.9f && radius < 19.7f));
        rock->orbit_radius = radius;
        rock->orbit_angle = rng_range(0.0f, TAU);
        rock->orbit_speed = 0.035f / (radius * sqrtf(radius));
        rock->height = (rng_unit() + rng_unit() + rng_unit() - 1.5f) * (0.35f + radius * 0.02f);
        float size = rng_unit();
        rock->scale = 0.06f + size * size * 0.3f;
        vec3 color = ring_color(radius);
        float shade = rng_range(0.8f, 1.1f);
        rock->color = mul(color, shade);
        rock->emissive = 0.0f;
        if (rng_unit() < 0.07f) {  // Scattered glowing crystals.
            rock->color = rng_unit() < 0.5f ? v3(0.35f, 0.95f, 1.0f) : v3(1.0f, 0.45f, 0.9f);
            rock->emissive = 0.65f;
        }
        rock->variant = (int)(rng_next() % ROCK_VARIANTS);
    }
}

static void build_ship(void) {
    static const float points[][3] = {
        {0.0f, 0.0f, 1.3f},  {-0.28f, 0.0f, 0.0f},   {0.28f, 0.0f, 0.0f},   {0.0f, 0.22f, 0.0f},  {0.0f, -0.15f, 0.0f},
        {0.0f, 0.0f, -0.7f}, {-1.1f, -0.05f, -0.6f}, {1.1f, -0.05f, -0.6f}, {0.0f, 0.6f, -0.65f},
    };
    static const int tris[SHIP_TRIS][3] = {{0, 3, 1}, {0, 2, 3}, {0, 1, 4}, {0, 4, 2}, {5, 1, 3}, {5, 3, 2},
                                           {5, 4, 1}, {5, 2, 4}, {1, 6, 5}, {2, 5, 7}, {3, 8, 5}};
    for (int t = 0; t < SHIP_TRIS; ++t) {
        vec3 p[3];
        for (int k = 0; k < 3; ++k)
            p[k] = v3(points[tris[t][k]][0], points[tris[t][k]][1], points[tris[t][k]][2]);
        vec3 n = normalize(cross(sub(p[1], p[0]), sub(p[2], p[0])));
        vec3 center = mul(add(add(p[0], p[1]), p[2]), 1.0f / 3.0f);
        if (dot(n, sub(center, v3(0.0f, 0.0f, 0.1f))) < 0.0f) n = mul(n, -1.0f);
        for (int k = 0; k < 3; ++k) {
            float* v = scene.ship_vertices[t * 3 + k];
            v[0] = p[k].x, v[1] = p[k].y, v[2] = p[k].z, v[3] = n.x, v[4] = n.y, v[5] = n.z;
        }
    }
}

static void build_sphere(void) {
    for (int stack = 0; stack <= SPHERE_STACKS; ++stack) {
        float phi = (float)stack / SPHERE_STACKS * (TAU * 0.5f);
        for (int slice = 0; slice <= SPHERE_SLICES; ++slice) {
            float theta = (float)slice / SPHERE_SLICES * TAU;
            float* v = scene.sphere_vertices[stack * (SPHERE_SLICES + 1) + slice];
            v[0] = v[3] = sinf(phi) * cosf(theta);
            v[1] = v[4] = cosf(phi);
            v[2] = v[5] = sinf(phi) * sinf(theta);
            v[6] = (float)slice / SPHERE_SLICES;
            v[7] = (float)stack / SPHERE_STACKS;
        }
    }
    for (int stack = 0; stack < SPHERE_STACKS; ++stack) {
        for (int slice = 0; slice < SPHERE_SLICES; ++slice) {
            uint16_t a = (uint16_t)(stack * (SPHERE_SLICES + 1) + slice), b = (uint16_t)(a + SPHERE_SLICES + 1);
            uint16_t* out = scene.sphere_indices + (stack * SPHERE_SLICES + slice) * 6;
            out[0] = a, out[1] = (uint16_t)(a + 1), out[2] = b;
            out[3] = (uint16_t)(a + 1), out[4] = (uint16_t)(b + 1), out[5] = b;
        }
    }
}

static void build_textures(void) {
    for (int i = 0; i < 256; ++i)
        lattice[i] = rng_unit();
    for (int y = 0; y < SKY_H; ++y) {
        for (int x = 0; x < SKY_W; ++x) {
            float u = (float)x / SKY_W * 8.0f, v = (float)y / SKY_H * 4.0f;
            float cloud = fbm(u, v, 8), band = 1.0f - fabsf((float)y / SKY_H - 0.5f) * 2.0f;
            float n = fmaxf(cloud - 0.42f, 0.0f) * 2.2f * band;
            float teal = fmaxf(fbm(u + 7.0f, v + 2.0f, 8) - 0.47f, 0.0f) * 2.4f * band;
            scene.sky_pixels[y * SKY_W + x] = rgba(0.008f + n * 0.5f * fbm(u + 3.0f, v, 8),
                                                   0.01f + n * 0.08f + teal * 0.3f, 0.03f + n * 0.55f + teal * 0.38f);
        }
    }
    // Stars are crisp points; at the sky radius these sizes map to about 1-3 px.
    for (int i = 0; i < STARS; ++i) {
        vec3 d = rng_direction();
        float brightness = rng_unit(), tint = rng_unit();
        brightness = 0.25f + 0.75f * brightness * brightness;
        ParticleVertex* star = &scene.stars[i];
        star->x = d.x, star->y = d.y, star->z = d.z;
        star->size = 0.28f + 0.45f * brightness;
        star->r = (uint8_t)(255.0f * brightness * (tint > 0.8f ? 1.0f : 0.8f));
        star->g = (uint8_t)(255.0f * brightness * 0.88f);
        star->b = (uint8_t)(255.0f * brightness * (tint < 0.3f ? 1.0f : 0.82f));
        star->a = 255;
    }
    for (int y = 0; y < PLANET_H; ++y) {
        for (int x = 0; x < PLANET_W; ++x) {
            float u = (float)x / PLANET_W * 8.0f, v = (float)y / PLANET_H * 4.0f;
            float turbulence = fbm(u, v * 2.0f, 8);
            float bands = 0.5f + 0.5f * sinf((float)y / PLANET_H * 38.0f + turbulence * 5.0f);
            float fine = 0.5f + 0.5f * sinf((float)y / PLANET_H * 110.0f + turbulence * 9.0f);
            // Cream, orange and rust bands of a gas giant.
            float r = 0.62f + 0.33f * bands, g = 0.4f + 0.42f * bands * bands,
                  b = 0.26f + 0.46f * bands * bands * bands;
            float shade = 0.85f + 0.15f * fine;
            scene.planet_pixels[y * PLANET_W + x] = rgba(r * shade, g * shade, b * shade);
        }
    }
    for (int i = 0; i < 256; ++i) {
        float a = (float)i / 256.0f * TAU;
        scene.sine[i] = (uint8_t)(127.5f + 127.0f * sinf(a));
        scene.palette[i] = rgba(0.5f + 0.5f * sinf(a), 0.35f + 0.35f * sinf(a + 2.0f), 0.8f + 0.2f * sinf(a + 4.0f));
    }
    for (int y = 0; y < PLASMA; ++y) {
        for (int x = 0; x < PLASMA; ++x) {
            float dx = (float)x - PLASMA * 0.5f, dy = (float)y - PLASMA * 0.5f;
            scene.plasma_distance[y * PLASMA + x] =
                (uint8_t)((int)(sqrtf(dx * dx + dy * dy) * (512.0f / PLASMA)) & 255);
        }
    }
}

// (2,3) torus knot whose radius breathes over time.
static vec3 knot_curve(float t, float breathe) {
    float r = 3.2f + 1.1f * cosf(3.0f * t) + breathe;
    return v3(r * cosf(2.0f * t), 1.5f * sinf(3.0f * t), r * sinf(2.0f * t));
}

static void spawn_particle(Particle* particle, float time) {
    float t = rng_range(0.0f, TAU);
    vec3 at = knot_curve(t, 0.25f * sinf(time * 0.9f));
    vec3 out = normalize(add(rng_direction(), mul(normalize(at), 0.8f)));
    particle->position = add(at, mul(out, 0.6f));
    particle->velocity = mul(out, rng_range(0.02f, 0.06f));
    particle->age = 0.0f;
    particle->life = rng_range(120.0f, 300.0f);
}

static void build_scene(void) {
    rng_state = 0x0c0ffee5u;
    build_rocks();
    build_ship();
    build_sphere();
    build_textures();
    for (int i = 0; i < KNOT_U; ++i) {
        for (int j = 0; j < KNOT_V; ++j) {
            int a = i * KNOT_V + j, b = ((i + 1) % KNOT_U) * KNOT_V + j;
            int c = i * KNOT_V + (j + 1) % KNOT_V, d = ((i + 1) % KNOT_U) * KNOT_V + (j + 1) % KNOT_V;
            uint16_t* out = scene.knot_indices + (i * KNOT_V + j) * 6;
            out[0] = (uint16_t)a, out[1] = (uint16_t)c, out[2] = (uint16_t)b;
            out[3] = (uint16_t)b, out[4] = (uint16_t)c, out[5] = (uint16_t)d;
        }
    }
    for (int j = 0; j < KNOT_V; ++j) {
        frame_data.cos_v[j] = cosf((float)j / KNOT_V * TAU);
        frame_data.sin_v[j] = sinf((float)j / KNOT_V * TAU);
    }
    // Start particles at staggered ages so the load is steady from the first frame.
    for (int i = 0; i < PARTICLES; ++i) {
        Particle* particle = &scene.particles[i];
        spawn_particle(particle, 0.0f);
        particle->age = rng_unit() * particle->life;
        particle->position = add(particle->position, mul(particle->velocity, particle->age * 0.5f));
    }
    scene.ready = 1;
}

// --- GL resources ------------------------------------------------------------------------

static GLuint compile(GLenum type, const char* defines, const char* source) {
    GLuint shader = glCreateShader(type);
    const char* sources[2] = {defines, source};
    glShaderSource(shader, 2, sources, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {0};
        glGetShaderInfoLog(shader, sizeof(log) - 1, NULL, log);
        snprintf(gl.error, sizeof(gl.error), "shader compile failed: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static int link_program(Program* program, const char* defines, const char* vertex, const char* fragment) {
    memset(program, 0, sizeof(*program));
    GLuint vs = compile(GL_VERTEX_SHADER, defines, vertex);
    GLuint fs = vs ? compile(GL_FRAGMENT_SHADER, defines, fragment) : 0;
    if (!fs) {
        if (vs) glDeleteShader(vs);
        return 0;
    }
    GLuint id = glCreateProgram();
    glAttachShader(id, vs);
    glAttachShader(id, fs);
    glBindAttribLocation(id, ATTR_POS, "a_pos");
    glBindAttribLocation(id, ATTR_NRM, "a_nrm");
    glBindAttribLocation(id, ATTR_UV, "a_uv");
    glBindAttribLocation(id, ATTR_COL, "a_col");
    glLinkProgram(id);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512] = {0};
        glGetProgramInfoLog(id, sizeof(log) - 1, NULL, log);
        snprintf(gl.error, sizeof(gl.error), "program link failed: %s", log);
        glDeleteProgram(id);
        return 0;
    }
    program->id = id;
    program->mvp = glGetUniformLocation(id, "u_mvp");
    program->model = glGetUniformLocation(id, "u_model");
    program->color = glGetUniformLocation(id, "u_color");
    program->light = glGetUniformLocation(id, "u_light");
    program->eye = glGetUniformLocation(id, "u_eye");
    program->fog = glGetUniformLocation(id, "u_fog");
    program->tex = glGetUniformLocation(id, "u_tex");
    program->scale = glGetUniformLocation(id, "u_scale");
    return 1;
}

static GLuint make_buffer(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(target, buffer);
    glBufferData(target, size, data, usage);
    return buffer;
}

static GLuint make_texture(int width, int height, const void* pixels, GLenum wrap, int mipmaps) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    return texture;
}

static int create_gl(void) {
    gl.error[0] = 0;
    if (!link_program(&gl.lit, "", kLitVertex, kLitFragment) ||
        !link_program(&gl.planet, "#define UV\n", kLitVertex, kLitFragment) ||
        !link_program(&gl.knot, "#define WORLDTEX\n", kLitVertex, kLitFragment) ||
        !link_program(&gl.sky, "", kSkyVertex, kTextureFragment) ||
        !link_program(&gl.particle, "", kParticleVertex, kParticleFragment) ||
        !link_program(&gl.hud, "", kHudVertex, kTextureFragment)) {
        return 0;
    }
    gl.rock_vbo = make_buffer(GL_ARRAY_BUFFER, sizeof(scene.rock_vertices), scene.rock_vertices, GL_STATIC_DRAW);
    gl.star_vbo = make_buffer(GL_ARRAY_BUFFER, sizeof(scene.stars), scene.stars, GL_STATIC_DRAW);
    gl.ship_vbo = make_buffer(GL_ARRAY_BUFFER, sizeof(scene.ship_vertices), scene.ship_vertices, GL_STATIC_DRAW);
    gl.sphere_vbo = make_buffer(GL_ARRAY_BUFFER, sizeof(scene.sphere_vertices), scene.sphere_vertices, GL_STATIC_DRAW);
    gl.sphere_ibo =
        make_buffer(GL_ELEMENT_ARRAY_BUFFER, sizeof(scene.sphere_indices), scene.sphere_indices, GL_STATIC_DRAW);
    gl.knot_vbo = make_buffer(GL_ARRAY_BUFFER, sizeof(frame_data.knot_vertices), NULL, GL_STREAM_DRAW);
    gl.knot_ibo = make_buffer(GL_ELEMENT_ARRAY_BUFFER, sizeof(scene.knot_indices), scene.knot_indices, GL_STATIC_DRAW);
    gl.particle_vbo = make_buffer(GL_ARRAY_BUFFER, sizeof(frame_data.particle_vertices), NULL, GL_STREAM_DRAW);
    gl.hud_vbo = make_buffer(GL_ARRAY_BUFFER, 16 * sizeof(float), NULL, GL_STREAM_DRAW);
    gl.sky_texture = make_texture(SKY_W, SKY_H, scene.sky_pixels, GL_REPEAT, 1);
    gl.planet_texture = make_texture(PLANET_W, PLANET_H, scene.planet_pixels, GL_REPEAT, 1);
    gl.plasma_texture = make_texture(PLASMA, PLASMA, NULL, GL_REPEAT, 0);
    GLenum status = glGetError();
    if (status != GL_NO_ERROR) {
        snprintf(gl.error, sizeof(gl.error), "GL setup failed: 0x%04x", status);
        return 0;
    }
    return 1;
}

// --- Per-frame CPU work ------------------------------------------------------------------

static void update_knot(float time) {
    float breathe = 0.25f * sinf(time * 0.9f);
    const vec3 up = v3(0.0f, 1.0f, 0.0f);
    for (int i = 0; i < KNOT_U; ++i) {
        float t = (float)i / KNOT_U * TAU;
        vec3 center = knot_curve(t, breathe);
        vec3 tangent = normalize(sub(knot_curve(t + 0.002f, breathe), knot_curve(t - 0.002f, breathe)));
        vec3 x = normalize(cross(tangent, up));
        frame_data.ring_center[i] = center;
        frame_data.ring_x[i] = x;
        frame_data.ring_y[i] = cross(tangent, x);
    }
    for (int i = 0; i < KNOT_U; ++i) {
        float t = (float)i / KNOT_U * TAU;
        float swell = 0.06f * sinf(19.0f * t - 3.1f * time);
        vec3 center = frame_data.ring_center[i], x = frame_data.ring_x[i], y = frame_data.ring_y[i];
        for (int j = 0; j < KNOT_V; ++j) {
            float radius = 0.55f + swell + 0.12f * sinf(7.0f * t + 2.3f * time + (float)j * (TAU * 2.0f / KNOT_V));
            float c = frame_data.cos_v[j] * radius, s = frame_data.sin_v[j] * radius;
            float* v = frame_data.knot_vertices[i * KNOT_V + j];
            v[0] = center.x + x.x * c + y.x * s;
            v[1] = center.y + x.y * c + y.y * s;
            v[2] = center.z + x.z * c + y.z * s;
        }
    }
    for (int i = 0; i < KNOT_U; ++i) {
        const float (*next_ring)[6] = &frame_data.knot_vertices[((i + 1) % KNOT_U) * KNOT_V];
        const float (*prev_ring)[6] = &frame_data.knot_vertices[((i + KNOT_U - 1) % KNOT_U) * KNOT_V];
        float (*ring)[6] = &frame_data.knot_vertices[i * KNOT_V];
        for (int j = 0; j < KNOT_V; ++j) {
            int jn = (j + 1) % KNOT_V, jp = (j + KNOT_V - 1) % KNOT_V;
            vec3 du = v3(next_ring[j][0] - prev_ring[j][0], next_ring[j][1] - prev_ring[j][1],
                         next_ring[j][2] - prev_ring[j][2]);
            vec3 dv = v3(ring[jn][0] - ring[jp][0], ring[jn][1] - ring[jp][1], ring[jn][2] - ring[jp][2]);
            vec3 n = normalize(cross(dv, du));
            ring[j][3] = n.x, ring[j][4] = n.y, ring[j][5] = n.z;
        }
    }
}

static void update_particles(float time) {
    const vec3 up = v3(0.0f, 1.0f, 0.0f);
    for (int i = 0; i < PARTICLES; ++i) {
        Particle* particle = &scene.particles[i];
        particle->age += 1.0f;
        if (particle->age >= particle->life) spawn_particle(particle, time);
        vec3 p = particle->position;
        vec3 swirl = mul(normalize(cross(up, p)), 0.0012f);
        particle->velocity = add(mul(particle->velocity, 0.992f), sub(swirl, mul(p, 0.00035f)));
        particle->position = add(p, particle->velocity);
        float k = particle->age / particle->life, fade = k < 0.1f ? k * 10.0f : 1.0f - (k - 0.1f) / 0.9f;
        ParticleVertex* out = &frame_data.particle_vertices[i];
        out->x = particle->position.x, out->y = particle->position.y, out->z = particle->position.z;
        out->size = 0.1f + 0.18f * (1.0f - k);
        fade *= 0.04f;
        out->r = (uint8_t)(255.0f * fade * (1.0f - 0.7f * k));
        out->g = (uint8_t)(255.0f * fade * (0.55f - 0.15f * k));
        out->b = (uint8_t)(255.0f * fade * (0.25f + 0.75f * k));
        out->a = 255;
    }
}

static void update_plasma(int frame) {
    const uint8_t* sine = scene.sine;
    for (int y = 0; y < PLASMA; ++y) {
        for (int x = 0; x < PLASMA; ++x) {
            // Spatial frequencies are scaled so the pattern size does not depend on PLASMA.
            int value = sine[(x * 512 / PLASMA + frame * 3) & 255] + sine[(y * 384 / PLASMA - frame * 2) & 255] +
                        sine[((x + y) * 256 / PLASMA + frame) & 255] +
                        sine[(scene.plasma_distance[y * PLASMA + x] + frame * 4) & 255];
            frame_data.plasma_pixels[y * PLASMA + x] = scene.palette[((value >> 2) + frame) & 255];
        }
    }
}

// --- Drawing -----------------------------------------------------------------------------

static void attrib(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, size_t offset) {
    glEnableVertexAttribArray(index);
    glVertexAttribPointer(index, size, type, normalized, stride, (const void*)offset);
}

static void use_lit(const Program* program, vec3 eye) {
    glUseProgram(program->id);
    vec3 light = normalize(v3(0.5f, 0.8f, 0.3f));
    glUniform3f(program->light, light.x, light.y, light.z);
    glUniform3f(program->eye, eye.x, eye.y, eye.z);
    glUniform3f(program->fog, 0.02f, 0.025f, 0.06f);
    if (program->tex >= 0) glUniform1i(program->tex, 0);
}

static void draw_object(const Program* program, const float* view_projection, const float* model, vec3 color,
                        float emissive) {
    float mvp[16];
    mat_mul(mvp, view_projection, model);
    glUniformMatrix4fv(program->mvp, 1, GL_FALSE, mvp);
    glUniformMatrix4fv(program->model, 1, GL_FALSE, model);
    glUniform4f(program->color, color.x, color.y, color.z, emissive);
}

static void render(int frame, int ship_count, GLuint hud_texture, int hud_width, int hud_height) {
    const float time = (float)frame / 60.0f;
    const float* state = frame_data.ships;
    vec3 eye = v3(state[0], state[1], state[2]), target = v3(state[3], state[4], state[5]);
    float projection[16], view[16], view_projection[16], model[16];
    mat_perspective(projection, 60.0f * TAU / 360.0f, (float)gl.width / (float)gl.height, 0.3f, 400.0f);
    mat_look_at(view, eye, target, v3(0.0f, 1.0f, 0.0f));
    mat_mul(view_projection, projection, view);

    update_knot(time);
    update_particles(time);
    update_plasma(frame);

    glViewport(0, 0, gl.width, gl.height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glActiveTexture(GL_TEXTURE0);

    // Sky sphere around the eye, without depth.
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glUseProgram(gl.sky.id);
    glUniform1i(gl.sky.tex, 0);
    mat_model(model, eye, v3(0.0f, 1.0f, 0.0f), time * 0.004f, v3(150.0f, 150.0f, 150.0f));
    float mvp[16];
    mat_mul(mvp, view_projection, model);
    glUniformMatrix4fv(gl.sky.mvp, 1, GL_FALSE, mvp);
    glBindTexture(GL_TEXTURE_2D, gl.sky_texture);
    glBindBuffer(GL_ARRAY_BUFFER, gl.sphere_vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl.sphere_ibo);
    attrib(ATTR_POS, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), 0);
    glDisableVertexAttribArray(ATTR_NRM);
    attrib(ATTR_UV, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), 6 * sizeof(float));
    glDrawElements(GL_TRIANGLES, SPHERE_INDICES, GL_UNSIGNED_SHORT, 0);

    // Star points on the same eye-centred sphere.
    glDisableVertexAttribArray(ATTR_UV);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glUseProgram(gl.particle.id);
    glUniformMatrix4fv(gl.particle.mvp, 1, GL_FALSE, mvp);
    glUniform1f(gl.particle.scale, (float)gl.height * projection[5] * 0.5f);
    glBindBuffer(GL_ARRAY_BUFFER, gl.star_vbo);
    attrib(ATTR_POS, 4, GL_FLOAT, GL_FALSE, sizeof(ParticleVertex), 0);
    attrib(ATTR_COL, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(ParticleVertex), offsetof(ParticleVertex, r));
    glDrawArrays(GL_POINTS, 0, STARS);
    glDisableVertexAttribArray(ATTR_COL);
    glDisable(GL_BLEND);

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);

    // Backdrop gas giant that keeps its place in the upper right of the view.
    use_lit(&gl.planet, eye);
    vec3 forward = normalize(sub(target, eye));
    vec3 right = normalize(cross(forward, v3(0.0f, 1.0f, 0.0f)));
    vec3 planet = add(add(add(eye, mul(forward, 170.0f)), mul(right, 78.0f)), mul(cross(right, forward), 30.0f));
    float tilt[16], spin[16];
    mat_model(tilt, planet, v3(0.0f, 0.0f, 1.0f), 0.35f, v3(1.0f, 1.0f, 1.0f));
    mat_model(spin, v3(0.0f, 0.0f, 0.0f), v3(0.0f, 1.0f, 0.0f), time * 0.02f, v3(34.0f, 34.0f, 34.0f));
    mat_mul(model, tilt, spin);
    draw_object(&gl.planet, view_projection, model, v3(1.0f, 1.0f, 1.0f), 0.0f);
    glBindTexture(GL_TEXTURE_2D, gl.planet_texture);
    glBindBuffer(GL_ARRAY_BUFFER, gl.sphere_vbo);
    attrib(ATTR_POS, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), 0);
    attrib(ATTR_NRM, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), 3 * sizeof(float));
    attrib(ATTR_UV, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), 6 * sizeof(float));
    glDrawElements(GL_TRIANGLES, SPHERE_INDICES, GL_UNSIGNED_SHORT, 0);
    glDisableVertexAttribArray(ATTR_UV);

    // Asteroid ring: one draw call per rock.
    use_lit(&gl.lit, eye);
    glBindBuffer(GL_ARRAY_BUFFER, gl.rock_vbo);
    for (int i = 0; i < ASTEROIDS; ++i) {
        const Asteroid* rock = &scene.asteroids[i];
        float angle = rock->orbit_angle + rock->orbit_speed * (float)frame;
        vec3 position = v3(cosf(angle) * rock->orbit_radius, rock->height, sinf(angle) * rock->orbit_radius);
        float spin = rock->spin + rock->spin_speed * (float)frame;
        mat_model(model, position, rock->axis, spin, v3(rock->scale, rock->scale, rock->scale));
        draw_object(&gl.lit, view_projection, model, rock->color, rock->emissive);
        size_t base = (size_t)rock->variant * ROCK_VERTS * 6 * sizeof(float);
        attrib(ATTR_POS, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), base);
        attrib(ATTR_NRM, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), base + 3 * sizeof(float));
        glDrawArrays(GL_TRIANGLES, 0, ROCK_VERTS);
    }

    // Ships steered by the Java flocking step.
    static const float ship_colors[4][3] = {
        {0.9f, 0.35f, 0.25f}, {0.3f, 0.75f, 0.95f}, {0.95f, 0.85f, 0.3f}, {0.6f, 0.95f, 0.5f}};
    glBindBuffer(GL_ARRAY_BUFFER, gl.ship_vbo);
    attrib(ATTR_POS, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), 0);
    attrib(ATTR_NRM, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), 3 * sizeof(float));
    for (int i = 0; i < ship_count; ++i) {
        const float* ship = state + 8 + i * 6;
        vec3 forward = normalize(v3(ship[3], ship[4], ship[5]));
        if (dot(forward, forward) < 0.5f) forward = v3(0.0f, 0.0f, 1.0f);
        vec3 right = normalize(cross(v3(0.0f, 1.0f, 0.0f), forward));
        mat_basis(model, right, cross(forward, right), forward, v3(0.6f, 0.6f, 0.6f), v3(ship[0], ship[1], ship[2]));
        const float* color = ship_colors[i & 3];
        draw_object(&gl.lit, view_projection, model, v3(color[0], color[1], color[2]), 0.0f);
        glDrawArrays(GL_TRIANGLES, 0, SHIP_TRIS * 3);
    }

    // CPU-deformed knot with the per-frame plasma texture.
    use_lit(&gl.knot, eye);
    mat_model(model, v3(0.0f, 0.0f, 0.0f), v3(0.0f, 1.0f, 0.0f), time * 0.15f, v3(1.0f, 1.0f, 1.0f));
    draw_object(&gl.knot, view_projection, model, v3(0.35f, 0.4f, 0.55f), 0.9f);
    glBindTexture(GL_TEXTURE_2D, gl.plasma_texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, PLASMA, PLASMA, GL_RGBA, GL_UNSIGNED_BYTE, frame_data.plasma_pixels);
    glBindBuffer(GL_ARRAY_BUFFER, gl.knot_vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(frame_data.knot_vertices), frame_data.knot_vertices);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl.knot_ibo);
    attrib(ATTR_POS, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), 0);
    attrib(ATTR_NRM, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), 3 * sizeof(float));
    glDrawElements(GL_TRIANGLES, KNOT_INDICES, GL_UNSIGNED_SHORT, 0);
    glDisableVertexAttribArray(ATTR_NRM);

    // Additive particles, rotating with the knot frame.
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glDepthMask(GL_FALSE);
    glUseProgram(gl.particle.id);
    mat_mul(mvp, view_projection, model);
    glUniformMatrix4fv(gl.particle.mvp, 1, GL_FALSE, mvp);
    glUniform1f(gl.particle.scale, (float)gl.height * projection[5] * 0.5f);
    glBindBuffer(GL_ARRAY_BUFFER, gl.particle_vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(frame_data.particle_vertices), frame_data.particle_vertices);
    attrib(ATTR_POS, 4, GL_FLOAT, GL_FALSE, sizeof(ParticleVertex), 0);
    attrib(ATTR_COL, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(ParticleVertex), offsetof(ParticleVertex, r));
    glDrawArrays(GL_POINTS, 0, PARTICLES);
    glDisableVertexAttribArray(ATTR_COL);
    glDepthMask(GL_TRUE);

    // HUD texture prepared by Java (premultiplied alpha).
    if (hud_texture != 0 && hud_width > 0 && hud_height > 0) {
        glDisable(GL_DEPTH_TEST);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        float x0 = -1.0f + 24.0f * 2.0f / (float)gl.width, y0 = 1.0f - 24.0f * 2.0f / (float)gl.height;
        float x1 = x0 + (float)hud_width * 2.0f / (float)gl.width,
              y1 = y0 - (float)hud_height * 2.0f / (float)gl.height;
        const float quad[16] = {x0, y0, 0.0f, 0.0f, x1, y0, 1.0f, 0.0f, x0, y1, 0.0f, 1.0f, x1, y1, 1.0f, 1.0f};
        glUseProgram(gl.hud.id);
        glUniform1i(gl.hud.tex, 0);
        glBindTexture(GL_TEXTURE_2D, hud_texture);
        glBindBuffer(GL_ARRAY_BUFFER, gl.hud_vbo);
        glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(quad), quad);
        attrib(ATTR_POS, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), 0);
        attrib(ATTR_UV, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), 2 * sizeof(float));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(ATTR_UV);
    }
    glDisable(GL_BLEND);
}

// --- JNI ---------------------------------------------------------------------------------

JNIEXPORT jstring JNICALL Java_org_ogplay_probe_BenchNative_init(JNIEnv* env, jclass type) {
    (void)type;
    if (!scene.ready) build_scene();
    if (create_gl()) return NULL;
    __android_log_print(ANDROID_LOG_ERROR, "OGBench", "%s", gl.error);
    return (*env)->NewStringUTF(env, gl.error);
}

JNIEXPORT void JNICALL Java_org_ogplay_probe_BenchNative_resize(JNIEnv* env, jclass type, jint width, jint height) {
    (void)env;
    (void)type;
    gl.width = width > 0 ? width : 1;
    gl.height = height > 0 ? height : 1;
}

JNIEXPORT void JNICALL Java_org_ogplay_probe_BenchNative_frame(JNIEnv* env, jclass type, jint frame, jfloatArray state,
                                                               jint ships, jint hud_texture, jint hud_width,
                                                               jint hud_height) {
    (void)type;
    if (ships < 0) ships = 0;
    if (ships > MAX_SHIPS) ships = MAX_SHIPS;
    (*env)->GetFloatArrayRegion(env, state, 0, 8 + ships * 6, frame_data.ships);
    if ((*env)->ExceptionCheck(env)) return;
    render(frame, ships, (GLuint)hud_texture, hud_width, hud_height);
}
