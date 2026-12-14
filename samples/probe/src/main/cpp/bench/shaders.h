// GLSL ES 1.00 sources. Variants are selected with #define prefixes when linking.
#pragma once

namespace bench {

// Lit geometry: palette props, facades (FACADE), wet ground (GROUND), GPU skinning (SKINNED),
// spotlight shadows (SHADOWED) and the cheaper planar-reflection pass (REFLECTED).
static const char kLitVertex[] = R"(
attribute vec3 a_pos;
attribute vec4 a_normal;
attribute vec2 a_uv;
attribute vec4 a_color;
#ifdef SKINNED
attribute vec4 a_bones;
attribute vec4 a_weights;
uniform vec4 u_bones[63];
#endif
uniform mat4 u_viewproj;
uniform mat4 u_model;
#ifdef SHADOWED
uniform mat4 u_shadowmat;
varying vec4 v_shadow;
#endif
varying vec3 v_wpos;
varying vec3 v_nrm;
varying vec2 v_uv;
varying vec4 v_col;
void main() {
  vec4 p = vec4(a_pos, 1.0);
  vec3 n = a_normal.xyz;
#ifdef SKINNED
  ivec4 b = ivec4(a_bones) * 3;
  vec4 r0 = u_bones[b.x] * a_weights.x + u_bones[b.y] * a_weights.y + u_bones[b.z] * a_weights.z + u_bones[b.w] * a_weights.w;
  vec4 r1 = u_bones[b.x + 1] * a_weights.x + u_bones[b.y + 1] * a_weights.y + u_bones[b.z + 1] * a_weights.z + u_bones[b.w + 1] * a_weights.w;
  vec4 r2 = u_bones[b.x + 2] * a_weights.x + u_bones[b.y + 2] * a_weights.y + u_bones[b.z + 2] * a_weights.z + u_bones[b.w + 2] * a_weights.w;
  p = vec4(dot(r0, p), dot(r1, p), dot(r2, p), 1.0);
  n = vec3(dot(r0.xyz, n), dot(r1.xyz, n), dot(r2.xyz, n));
#endif
  vec4 w = u_model * p;
  v_wpos = w.xyz;
  v_nrm = mat3(u_model[0].xyz, u_model[1].xyz, u_model[2].xyz) * n;
  v_uv = a_uv;
  v_col = a_color;
#ifdef SHADOWED
  v_shadow = u_shadowmat * w;
#endif
  gl_Position = u_viewproj * w;
}
)";

// Shared by the dome, distant surfaces and their reflections. The horizon is a band of
// scattered city light; the sky above and the streets below recede into cooler colours.
static const char kAtmosphere[] = R"(
uniform vec3 u_moondir;
uniform vec3 u_mooncolor;
uniform vec3 u_ambsky;
uniform vec4 u_fogcolor;
vec3 atmosphere(vec3 ray) {
  float up = max(ray.y, 0.0);
  float haze = exp(-up * 7.2 + min(ray.y, 0.0) * 3.8);
  float facing = max(dot(ray, u_moondir), 0.0);
  float halo = facing * facing;
  halo *= halo;
  vec3 blue = u_ambsky * mix(vec3(0.64, 0.73, 0.97), vec3(0.08, 0.13, 0.20), smoothstep(0.0, 0.58, up));
  vec3 glow = u_fogcolor.rgb * (0.76 + 0.52 * facing);
  return mix(blue, glow, haze) + u_mooncolor * (0.26 * halo * halo);
}
)";

static const char kLitFragment[] = R"(
uniform sampler2D u_tex;
uniform sampler2D u_tex2;
uniform sampler2D u_tex3;
uniform sampler2D u_shadow;
uniform vec4 u_tint;
uniform vec4 u_params;
uniform vec3 u_eye;
uniform vec4 u_lightpos[4];
uniform vec4 u_lightcolor[4];
uniform vec3 u_ambground;
uniform vec4 u_fog;
uniform vec4 u_spotpos;
uniform vec4 u_spotdir;
uniform vec4 u_spotcolor;
uniform vec4 u_screen;
uniform float u_time;
#ifdef SHADOWED
varying vec4 v_shadow;
#endif
varying vec3 v_wpos;
varying vec3 v_nrm;
varying vec2 v_uv;
varying vec4 v_col;

float unpackDepth(vec4 c) { return dot(c, vec4(1.0, 1.0 / 255.0, 1.0 / 65025.0, 1.0 / 16581375.0)); }

void main() {
  vec3 toEye = u_eye - v_wpos;
  float dist = length(toEye);
  vec3 V = toEye / dist;
  vec3 N = normalize(v_nrm);
  vec3 albedo;
  vec3 emissive;
  float gloss;
  float ao = v_col.r;
#if defined(FACADE)
  albedo = texture2D(u_tex, v_uv).rgb;
  vec3 glow = texture2D(u_tex2, v_uv).rgb;
  // One tile spans eight storeys. Vary temperature by floor and occupancy by bay,
  // keeping the same windows in the main view and the wet-street reflection.
  vec2 cell = floor(v_uv * 8.0);
  float seed = cell.y + floor(v_col.b * 255.0 + 0.5) * 7.37;
  vec2 h = fract(sin(vec2(seed * 1.317, seed * 2.731 + cell.x * 13.17)) * 4375.85);
  vec3 white = mix(vec3(1.0, 0.54, 0.20), vec3(0.34, 0.69, 1.0), step(0.47, h.x));
  // The coloured LED mullions stay on even when the adjacent office is dark.
  float led = smoothstep(0.045, 0.20, max(glow.r, glow.b) - min(glow.r, glow.g));
  float room = step(0.15, h.y) * (0.40 + 0.50 * fract(h.y * 7.13));
  emissive = glow * mix(white * room, vec3(1.22), led) * u_params.x;
  gloss = clamp(0.9 - dot(albedo, vec3(1.6)), 0.05, 0.9);
  ao *= 0.55 + 0.45 * clamp(v_wpos.y * 0.04, 0.0, 1.0);
#elif defined(GROUND)
  vec2 wuv = v_wpos.xz;
  vec3 wet = texture2D(u_tex3, wuv * 0.02).rgb;
  albedo = texture2D(u_tex, wuv * u_params.z).rgb * (0.75 + 0.5 * wet.g);
  float puddle = smoothstep(0.15, 0.55, wet.r);
  vec2 rip = vec2(texture2D(u_tex3, wuv * 0.37 + vec2(u_time * 0.11, 0.0)).b,
                  texture2D(u_tex3, wuv * 0.31 - vec2(0.0, u_time * 0.13)).b) - 0.5;
  N = normalize(vec3(rip.x * 0.6, 1.0, rip.y * 0.6));
  emissive = vec3(0.0);
  gloss = 0.4 + 0.6 * puddle;
#else
  // The eight vertical signs share one palette row range. Rotate tiles per tower.
  vec2 uv = v_uv;
  if (uv.y >= 0.5625) uv.x = fract(uv.x + floor(v_col.b * 7.999) * 0.125);
  vec4 tex = texture2D(u_tex, uv);
  float em = step(0.5, v_uv.y);
  vec3 tint = mix(vec3(1.0), u_tint.rgb, v_col.g);
  albedo = tex.rgb * tint * (1.0 - em);
  emissive = tex.rgb * tint * em * u_params.x;
  gloss = u_params.y;
#endif
  vec3 light = mix(u_ambground, u_ambsky, N.y * 0.5 + 0.5) * ao;
  light += u_mooncolor * max(dot(N, u_moondir), 0.0) * ao;
  vec3 spec = vec3(0.0);
  for (int i = 0; i < 4; i++) {
    vec3 L = u_lightpos[i].xyz - v_wpos;
    float d2 = dot(L, L);
    float att = max(0.0, 1.0 - d2 * u_lightpos[i].w);
    att *= att;
    L *= inversesqrt(d2);
    light += u_lightcolor[i].rgb * (max(dot(N, L), 0.0) * att);
    spec += u_lightcolor[i].rgb * (pow(max(dot(N, normalize(L + V)), 0.0), 32.0) * att * gloss);
  }
#ifdef SHADOWED
  vec3 Ls = u_spotpos.xyz - v_wpos;
  float ds = length(Ls);
  Ls /= ds;
  float cone = smoothstep(u_spotpos.w, u_spotdir.w, dot(-Ls, u_spotdir.xyz));
  if (cone > 0.0) {
    vec3 sc = v_shadow.xyz / v_shadow.w * 0.5 + 0.5;
    float lit = step(sc.z - 0.003, unpackDepth(texture2D(u_shadow, sc.xy)));
    vec3 spot = u_spotcolor.rgb * (cone * lit / (1.0 + ds * ds * u_spotcolor.w));
    light += spot * max(dot(N, Ls), 0.0);
    spec += spot * pow(max(dot(N, normalize(Ls + V)), 0.0), 48.0) * gloss * 2.0;
  }
#endif
  float edge = 1.0 - clamp(dot(N, V), 0.0, 1.0);
  float fres = edge * edge * edge * edge;
  vec3 R = reflect(-V, N);
  vec3 env = mix(u_ambground, u_ambsky, smoothstep(-0.4, 0.45, R.y));
  float back = max(dot(-V, u_moondir), 0.0);
  vec3 rim = (env + u_mooncolor * (0.18 + back * back)) * fres * (0.22 + 0.55 * gloss);
#if !defined(GROUND) && !defined(FACADE) && !defined(SKINNED)
  // Neon kickers on opposite sides of the courier's suit.
  vec3 neon = mix(vec3(0.04, 1.1, 1.65), vec3(1.55, 0.04, 0.54), smoothstep(-0.6, 0.6, N.x - N.z));
  rim += neon * edge * edge * u_params.w;
#endif
  vec3 color = albedo * light + spec + rim + emissive;
#ifdef GROUND
  vec2 suv = gl_FragCoord.xy * u_screen.xy + rip * (0.012 + 0.03 * puddle);
  vec3 mirror = texture2D(u_tex2, suv).rgb * 4.0;
  float f = 0.3 + 0.7 * pow(1.0 - max(V.y, 0.0), 4.0);
  color = color * (1.0 - 0.55 * puddle) + mirror * f * mix(0.18, 0.95, puddle);
#endif
  // Keep the first few blocks clear. Above the street layer the mist thins out.
  float height = max(v_wpos.y, 0.0);
  float density = u_fog.x * (0.38 + 0.62 * exp(-height * u_fog.y));
  float path = dist * mix(0.10, 1.0, smoothstep(140.0, 760.0, dist));
  float transmittance = exp(-path * density);
  // Keep light sources legible through the haze without lifting the unlit walls.
  color = mix(atmosphere(-V) + emissive * 0.74, color, transmittance);
#ifndef REFLECTED
  // Look down through a thin cloud deck on the descent. Reuse the tiled noise in the wet mask.
  if (u_eye.y > 530.0) {
    vec2 atCloud = u_eye.xz - V.xz * ((u_eye.y - 530.0) / max(V.y, 0.05));
    vec2 noise = texture2D(u_tex3, atCloud * 0.00085 + vec2(u_time * 0.006, 0.0)).rg;
    float cover = smoothstep(0.49, 0.90, dot(noise, vec2(0.35, 0.65)));
    cover *= smoothstep(530.0, 650.0, u_eye.y) * (1.0 - smoothstep(480.0, 530.0, height));
    color = mix(color, u_ambsky * 0.75 + u_fogcolor.rgb * 0.32, 0.48 * cover);
  }
#endif
#ifdef REFLECTED
  gl_FragColor = vec4(color * 0.25, 1.0);
#else
  gl_FragColor = vec4(color * 0.25, clamp(log(dist / u_fog.z) * u_fog.w, 0.0, 1.0));
#endif
}
)";

// Shadow-map depth, packed into RGBA8 because GLES 2.0 has no portable depth textures.
static const char kDepthVertex[] = R"(
attribute vec3 a_pos;
#ifdef SKINNED
attribute vec4 a_bones;
attribute vec4 a_weights;
uniform vec4 u_bones[63];
#endif
uniform mat4 u_viewproj;
uniform mat4 u_model;
varying float v_depth;
void main() {
  vec4 p = vec4(a_pos, 1.0);
#ifdef SKINNED
  ivec4 b = ivec4(a_bones) * 3;
  vec4 r0 = u_bones[b.x] * a_weights.x + u_bones[b.y] * a_weights.y + u_bones[b.z] * a_weights.z + u_bones[b.w] * a_weights.w;
  vec4 r1 = u_bones[b.x + 1] * a_weights.x + u_bones[b.y + 1] * a_weights.y + u_bones[b.z + 1] * a_weights.z + u_bones[b.w + 1] * a_weights.w;
  vec4 r2 = u_bones[b.x + 2] * a_weights.x + u_bones[b.y + 2] * a_weights.y + u_bones[b.z + 2] * a_weights.z + u_bones[b.w + 2] * a_weights.w;
  p = vec4(dot(r0, p), dot(r1, p), dot(r2, p), 1.0);
#endif
  gl_Position = u_viewproj * (u_model * p);
  v_depth = gl_Position.z / gl_Position.w * 0.5 + 0.5;
}
)";

static const char kDepthFragment[] = R"(
varying float v_depth;
void main() {
  vec4 enc = fract(vec4(1.0, 255.0, 65025.0, 16581375.0) * v_depth);
  enc -= enc.yzww * vec4(1.0 / 255.0, 1.0 / 255.0, 1.0 / 255.0, 0.0);
  gl_FragColor = enc;
}
)";

static const char kSkyVertex[] = R"(
attribute vec3 a_pos;
uniform mat4 u_viewproj;
uniform vec3 u_eye;
varying vec3 v_dir;
void main() {
  v_dir = a_pos;
  gl_Position = (u_viewproj * vec4(u_eye + a_pos * 1500.0, 1.0)).xyww;
}
)";

static const char kSkyFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_params;
varying vec3 v_dir;
void main() {
  vec3 d = normalize(v_dir);
  float elevation = asin(clamp(d.y, -1.0, 1.0)) / 1.5708;
  float azimuth = atan(d.z, d.x) / 6.28318 + 0.5 + u_params.y;
  // The original dome provides cloud detail only, so its baked sunset cannot tint every shot.
  vec3 cloud = texture2D(u_tex, vec2(azimuth, clamp(elevation, 0.006, 0.994))).rgb;
  float detail = dot(cloud, vec3(1.0, 0.5, 0.5)) * (1.0 + 5.0 * max(elevation, 0.0));
  float veil = smoothstep(0.0, 0.09, elevation);
  vec3 c = atmosphere(d) * (1.0 + veil * (detail - 0.32));
  c += u_params.x * u_mooncolor * veil * (0.25 + 0.75 * texture2D(u_tex, vec2(azimuth * 2.0, elevation)).b);
  gl_FragColor = vec4(c * 0.25, 1.0);
}
)";

// Hologram billboards: atlas frame in u_params, scanlines, flicker and glitch rows.
static const char kHoloVertex[] = R"(
attribute vec3 a_pos;
attribute vec2 a_uv;
uniform mat4 u_viewproj;
uniform mat4 u_model;
varying vec2 v_local;
varying vec3 v_wpos;
void main() {
  vec4 w = u_model * vec4(a_pos, 1.0);
  v_wpos = w.xyz;
  v_local = a_uv;
  gl_Position = u_viewproj * w;
}
)";

static const char kHoloFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_tint;
uniform vec3 u_eye;
uniform float u_time;
uniform vec4 u_fog;
uniform vec4 u_params;
varying vec2 v_local;
varying vec3 v_wpos;
void main() {
  // Billboards are double-sided; keep the artwork readable from behind.
  vec2 local = vec2(gl_FrontFacing ? v_local.x : 1.0 - v_local.x, v_local.y);
  float row = floor(local.y * 90.0);
  float glitch = step(0.985, fract(sin(row * 17.3 + floor(u_time * 14.0)) * 9131.7)) * 0.04;
  vec3 c = texture2D(u_tex, u_params.xy + local * u_params.zw + vec2(glitch, 0.0)).rgb;
  float scan = 0.75 + 0.25 * sin(v_local.y * 420.0 + u_time * 9.0);
  float edge = smoothstep(0.0, 0.03, v_local.x) * smoothstep(1.0, 0.97, v_local.x) *
               smoothstep(0.0, 0.04, v_local.y) * smoothstep(1.0, 0.96, v_local.y);
  float dist = length(u_eye - v_wpos);
  float fade = exp(-dist * u_fog.x * 0.5);
  gl_FragColor = vec4(c * u_tint.rgb * (scan * edge * u_tint.a * fade * 0.25), 0.0);
}
)";

// Additive volumetric cone/beam with soft silhouette edges and drifting dust.
static const char kConeVertex[] = R"(
attribute vec3 a_pos;
attribute vec4 a_normal;
attribute vec2 a_uv;
uniform mat4 u_viewproj;
uniform mat4 u_model;
varying vec3 v_wpos;
varying vec3 v_nrm;
varying vec2 v_uv;
void main() {
  vec4 w = u_model * vec4(a_pos, 1.0);
  v_wpos = w.xyz;
  v_nrm = mat3(u_model[0].xyz, u_model[1].xyz, u_model[2].xyz) * a_normal.xyz;
  v_uv = a_uv;
  gl_Position = u_viewproj * w;
}
)";

static const char kConeFragment[] = R"(
uniform sampler2D u_tex3;
uniform vec4 u_tint;
uniform vec3 u_eye;
uniform float u_time;
varying vec3 v_wpos;
varying vec3 v_nrm;
varying vec2 v_uv;
void main() {
  vec3 V = normalize(u_eye - v_wpos);
  float edge = pow(abs(dot(normalize(v_nrm), V)), 1.5);
  float along = pow(1.0 - v_uv.y, 1.6);
  float dust = 0.6 + 0.8 * texture2D(u_tex3, v_wpos.xz * 0.05 + vec2(0.0, v_wpos.y * 0.03 - u_time * 0.04)).b;
  float nearFade = clamp(length(u_eye - v_wpos) * 0.1 - 0.3, 0.0, 1.0);
  gl_FragColor = vec4(u_tint.rgb * (edge * along * dust * u_tint.a * nearFade * 0.25), 0.0);
}
)";

// Camera-facing particles built on the CPU; SMOKE breaks the disc up with noise.
static const char kParticleVertex[] = R"(
attribute vec3 a_pos;
attribute vec2 a_uv;
attribute vec4 a_color;
uniform mat4 u_viewproj;
varying vec2 v_uv;
varying vec4 v_col;
varying vec2 v_noise;
void main() {
  // Traffic ribbons use u + 2. Thrusters and lightning share their draw and keep unit gain.
  float trail = step(2.0, a_uv.x);
  v_uv = (a_uv - vec2(2.0 * trail, 0.0)) * 2.0 - 1.0;
  v_col = vec4(a_color.rgb * (1.0 + 1.5 * trail), a_color.a);
  v_noise = a_uv * 0.25 + a_pos.xz * 0.013;
  gl_Position = u_viewproj * vec4(a_pos, 1.0);
}
)";

static const char kParticleFragment[] = R"(
uniform sampler2D u_tex3;
varying vec2 v_uv;
varying vec4 v_col;
varying vec2 v_noise;
void main() {
  float r = dot(v_uv, v_uv);
  float a = max(0.0, 1.0 - r);
#ifdef SMOKE
  a *= 0.4 + 1.2 * texture2D(u_tex3, v_noise).b;
  gl_FragColor = vec4(v_col.rgb * 0.25, v_col.a * a * a);
#else
  gl_FragColor = vec4(v_col.rgb * (a * a * v_col.a * 0.25), 0.0);
#endif
}
)";

// Rain streaks animated entirely on the GPU inside a box that follows the camera.
static const char kRainVertex[] = R"(
attribute vec3 a_pos;
attribute vec2 a_uv;
uniform mat4 u_viewproj;
uniform vec3 u_eye;
uniform float u_time;
uniform vec4 u_params;
varying float v_alpha;
varying float v_side;
void main() {
  vec3 box = vec3(70.0, 46.0, 70.0);
  vec3 fall = vec3(2.5, -22.0, 1.0);
  vec3 p = fract(a_pos + (fall * u_time - u_eye) / box) * box - box * 0.5 + u_eye;
  vec3 dir = normalize(fall);
  vec3 toEye = normalize(u_eye - p);
  vec3 side = normalize(cross(dir, toEye));
  float dist = length(u_eye - p);
  float backlight = smoothstep(0.15, 0.88, dot(-toEye, u_params.yzw));
  float visible = smoothstep(0.8, 6.0, dist) * max(1.0 - dist / 38.0, 0.0);
  p += dir * (a_uv.x * 0.72) + side * (a_uv.y * 0.008);
  v_alpha = (1.0 - a_uv.x) * u_params.x * visible * mix(0.09, 1.0, backlight);
  v_side = a_uv.y;
  gl_Position = u_viewproj * vec4(p, 1.0);
}
)";

static const char kRainFragment[] = R"(
uniform vec4 u_tint;
varying float v_alpha;
varying float v_side;
void main() {
  gl_FragColor = vec4(u_tint.rgb * (v_alpha * (1.0 - v_side * v_side) * 0.25), 0.0);
}
)";

// Full-screen passes.
static const char kQuadVertex[] = R"(
attribute vec2 a_pos;
varying vec2 v_uv;
void main() {
  v_uv = a_pos * 0.5 + 0.5;
  gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

static const char kDownsampleFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_params;  // xy texel, z threshold, w knee in scene units (threshold < 0 copies)
varying vec2 v_uv;
void main() {
  vec2 o = u_params.xy;
  vec4 c = (texture2D(u_tex, v_uv + vec2(-o.x, -o.y)) + texture2D(u_tex, v_uv + vec2(o.x, -o.y)) +
            texture2D(u_tex, v_uv + vec2(-o.x, o.y)) + texture2D(u_tex, v_uv + vec2(o.x, o.y))) * 0.25;
  if (u_params.z >= 0.0) {
    float luma = dot(c.rgb, vec3(0.299, 0.587, 0.114)) * 4.0;
    float peak = max(c.r, max(c.g, c.b)) * 4.0;
    float k = clamp((mix(luma, peak, 0.55) - u_params.z) / u_params.w, 0.0, 1.0);
    c.rgb *= k * k;
  }
  gl_FragColor = c;
}
)";

static const char kBlurFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_params;  // xy step
varying vec2 v_uv;
void main() {
  vec2 s = u_params.xy;
  vec4 c = texture2D(u_tex, v_uv) * 0.227027;
  c += (texture2D(u_tex, v_uv + s * 1.384615) + texture2D(u_tex, v_uv - s * 1.384615)) * 0.316216;
  c += (texture2D(u_tex, v_uv + s * 3.230769) + texture2D(u_tex, v_uv - s * 3.230769)) * 0.070270;
  gl_FragColor = c;
}
)";

static const char kCopyFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_params;
varying vec2 v_uv;
void main() { gl_FragColor = texture2D(u_tex, v_uv) * u_params.x; }
)";

static const char kCompositeFragment[] = R"(
uniform sampler2D u_tex;    // scene in quarter scale (0..4 HDR range), alpha = log depth
uniform sampler2D u_tex2;   // bloom
uniform sampler2D u_tex3;   // half-resolution blurred scene for depth of field
uniform sampler2D u_shadow; // colour-grading LUT 256x16
uniform vec4 u_post0;  // exposure, bloom, focus (log depth), focus range
uniform vec4 u_post1;  // motion blur, letterbox half-height, fade, flash
uniform vec4 u_post2;  // grain strength, vignette, aberration, saturation
uniform float u_time;  // loop-relative grain seed
uniform vec4 u_post3;  // dof strength, aspect, near, log(far/near)
uniform mat4 u_invviewproj;
uniform mat4 u_prevviewproj;
uniform vec3 u_eye;
varying vec2 v_uv;

vec3 displayColor(vec3 hdr) {
  // ACES filmic approximation, followed by the piecewise sRGB transfer function.
  vec3 x = max(hdr, vec3(0.0));
  vec3 c = clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);
  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}

vec3 grade(vec3 c) {
  // Each blue slice spans exactly 16 texels. Offset red and green to texel centres only once.
  vec3 index = clamp(c, 0.0, 1.0) * 15.0;
  float slice = floor(index.b);
  vec2 uv = (index.rg + 0.5) / vec2(256.0, 16.0);
  vec2 uv0 = uv + vec2(slice / 16.0, 0.0);
  vec2 uv1 = uv + vec2(min(slice + 1.0, 15.0) / 16.0, 0.0);
  return mix(texture2D(u_shadow, uv0).rgb, texture2D(u_shadow, uv1).rgb, fract(index.b));
}

void main() {
  float bar = u_post1.y;
  if (abs(v_uv.y - 0.5) > 0.5 - bar) { gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0); return; }
  vec4 scene = texture2D(u_tex, v_uv);
  vec3 c = scene.rgb;
  // Camera motion blur by reprojecting the reconstructed world position into the previous frame.
  if (u_post1.x > 0.001) {
    float dist = u_post3.z * exp(scene.a / u_post3.w);
    vec4 far = u_invviewproj * vec4(v_uv * 2.0 - 1.0, 1.0, 1.0);
    vec3 ray = normalize(far.xyz / far.w - u_eye);
    vec4 prev = u_prevviewproj * vec4(u_eye + ray * dist, 1.0);
    vec2 velocity = (v_uv - (prev.xy / prev.w * 0.5 + 0.5)) * u_post1.x;
    velocity = clamp(velocity, vec2(-0.05), vec2(0.05));
    for (int i = 1; i < 6; i++) c += texture2D(u_tex, v_uv - velocity * (float(i) / 5.0)).rgb;
    c /= 6.0;
  }
  // Chromatic aberration toward the frame edges.
  vec2 fromCenter = v_uv - 0.5;
  float ab = u_post2.z * dot(fromCenter, fromCenter);
  c.r = mix(c.r, texture2D(u_tex, v_uv - fromCenter * ab).r, 0.85);
  c.b = mix(c.b, texture2D(u_tex, v_uv + fromCenter * ab).b, 0.85);
  // Depth of field.
  float coc = clamp(abs(scene.a - u_post0.z) * u_post0.w, 0.0, 1.0) * u_post3.x;
  c = mix(c, texture2D(u_tex3, v_uv).rgb, coc);
  c = (c + texture2D(u_tex2, v_uv).rgb * u_post0.y) * 4.0;
  // Explosion flash scatters warm light before tonemapping, preserving the cool shadows.
  c += vec3(1.0, 0.155, 0.017) * u_post1.w / (1.0 + 16.0 * dot(fromCenter, fromCenter));
  c = grade(displayColor(c * u_post0.x));
  float luma = dot(c, vec3(0.299, 0.587, 0.114));
  c = mix(vec3(luma), c, u_post2.w);
  float vig = 1.0 - u_post2.y * dot(fromCenter * vec2(u_post3.y, 1.0), fromCenter * vec2(u_post3.y, 1.0));
  c *= vig;
  float grain = fract(sin(dot(v_uv * 1000.0 + u_time, vec2(12.9898, 78.233))) * 43758.5453) - 0.5;
  c += grain * u_post2.x;
  c *= 1.0 - u_post1.z;
  gl_FragColor = vec4(c, 1.0);
}
)";

}  // namespace bench
