// GLSL ES 1.00 sources. HDR colours are stored as sqrt(c / 6) in RGBA8 targets; the scene target
// keeps logarithmic depth in alpha for motion blur.
#pragma once

namespace bench {

// Sun, sky and haze shared by every world shader. u_warm.w is the glow around the sun.
static const char kAtmosphere[] = R"(
uniform vec3 u_eye, u_sundir, u_suncolor, u_cool, u_zenith;
uniform vec4 u_warm, u_fog;  // density, height fog, 1 / height scale, ambient
uniform vec4 u_encode;       // 1 / near, 1 / log(far / near), time, unused

vec3 horizon(float d) {
    float w = 0.5 * d + 0.5;
    return mix(u_cool, u_warm.rgb, w * w * w);
}
vec3 haze(vec3 dir) {
    float d = dot(dir, u_sundir);
    return horizon(d) + vec3(1.0, 0.55, 0.22) * (0.75 * u_warm.w * pow(max(d, 0.0), 14.0));
}
vec3 skyColor(vec3 dir) {
    float d = dot(dir, u_sundir);
    float t = clamp(dir.y, 0.0, 1.0), up = (1.0 - t) * (1.0 - t);
    vec3 hor = horizon(d);
    vec3 high = (hor * 0.22 + u_zenith * 1.5) * up + u_zenith * (1.0 - up);
    vec3 c = mix(high, hor, exp(-6.5 * t));
    float s = max(d, 0.0);
    return c + u_warm.w * (vec3(1.0, 0.55, 0.22) * (0.75 * pow(s, 14.0)) + vec3(1.0, 0.7, 0.4) * (2.2 * pow(s, 160.0)));
}
float fogAmount(vec3 pos) {
    float h = 1.0 + u_fog.y * exp(-max(pos.y, -200.0) * u_fog.z);
    h *= 0.25 + 0.75 * exp(-max(pos.y, 0.0) / 2600.0);
    return 1.0 - exp(-length(pos - u_eye) * u_fog.x * h);
}
vec4 encodeScene(vec3 c, float depth) {
    return vec4(sqrt(clamp(c / 6.0, 0.0, 1.0)), clamp(log(depth * u_encode.x) * u_encode.y, 0.0, 1.0));
}
)";

static const char kLitVertex[] = R"(
attribute vec3 a_pos;
attribute vec4 a_normal;
attribute vec2 a_uv;
attribute vec4 a_color;
uniform mat4 u_viewproj, u_model;
varying vec3 v_pos, v_normal;
varying vec2 v_uv;
varying vec3 v_mask;  // occlusion, tint, seed
varying float v_depth;
#ifdef SKINNED
attribute vec4 a_bones, a_weights;
uniform vec4 u_bones[63];
#endif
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
    vec4 world = u_model * p;
    v_pos = world.xyz;
    v_normal = mat3(u_model[0].xyz, u_model[1].xyz, u_model[2].xyz) * n;
    v_uv = a_uv;
    v_mask = a_color.rgb;
    gl_Position = u_viewproj * world;
    v_depth = gl_Position.w;
}
)";

static const char kLitFragment[] = R"(
uniform sampler2D u_tex, u_tex2, u_shadow, u_shadow2;
uniform mat4 u_shadowmat, u_shadowmat2;
uniform vec4 u_tint, u_params;    // instance tint and emission gain; seed, fog scale, 1 / shadow sizes
uniform vec4 u_emit;              // emission colour, share taken from the albedo
uniform vec4 u_shipshade;         // centre and reciprocal extents of the dusk under the mothership
uniform float u_shipdusk;
uniform vec4 u_lightpos[2];       // position, 1 / radius
uniform vec3 u_lightcolor[2];
varying vec3 v_pos, v_normal;
varying vec2 v_uv;
varying vec3 v_mask;
varying float v_depth;

float unpackDepth(vec4 c) { return dot(c, vec4(1.0, 1.0 / 255.0, 1.0 / 65025.0, 1.0 / 16581375.0)); }

float shadowTap(sampler2D map, vec2 uv, float z) { return step(z, unpackDepth(texture2D(map, uv))); }

// Bilinear comparison of the four nearest texels.
float shadowSample(sampler2D map, vec3 p, float texel) {
    vec2 at = p.xy / texel - 0.5, f = fract(at), uv = (floor(at) + 0.5) * texel;
    float a = shadowTap(map, uv, p.z), b = shadowTap(map, uv + vec2(texel, 0.0), p.z);
    float c = shadowTap(map, uv + vec2(0.0, texel), p.z), d = shadowTap(map, uv + vec2(texel, texel), p.z);
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

void main() {
    vec4 texel = texture2D(u_tex, v_uv);
    vec3 mask = texture2D(u_tex2, v_uv).rgb;
    vec3 albedo = texel.rgb * texel.rgb;
    albedo = mix(albedo, albedo * u_tint.rgb * 1.4, v_mask.y);
    vec3 n = normalize(v_normal);
    vec3 view = normalize(u_eye - v_pos);
#ifdef TWOSIDED
    n = dot(n, view) < 0.0 ? -n : n;
#endif
    float ao = v_mask.x, gloss = mask.r, metal = mask.b;
    float nl = max(dot(n, u_sundir), 0.0);

    float lit = nl > 0.0 ? 1.0 : 0.0;
    if (nl > 0.0) {
        vec3 offset = v_pos + n * u_params.w;
        vec4 s = u_shadowmat * vec4(offset, 1.0);
        vec3 sp = s.xyz * 0.5 + 0.5;
        vec2 edge = abs(s.xy);
        if (max(edge.x, edge.y) < 0.99) lit = mix(shadowSample(u_shadow, sp - vec3(0.0, 0.0, 0.0006), u_params.z), 1.0, smoothstep(0.85, 0.99, max(edge.x, edge.y)));
        s = u_shadowmat2 * vec4(v_pos + n * (u_params.w * 0.1), 1.0);
        sp = s.xyz * 0.5 + 0.5;
        edge = abs(s.xy);
        if (max(edge.x, max(edge.y, abs(s.z))) < 0.99) lit *= shadowSample(u_shadow2, sp - vec3(0.0, 0.0, 0.0015), 1.0 / 1024.0);
    }
    vec2 under = (v_pos.xz - u_shipshade.xy) * u_shipshade.zw;
    float dusk = 1.0 - u_shipdusk * (1.0 - smoothstep(0.6, 1.1, dot(under, under)));

    // Light from the sky, warmer towards the sun, and bounced from the cloud deck.
    vec3 side = horizon(dot(n, u_sundir));
    float up = n.y * 0.5 + 0.5;
    vec3 ambient = mix(side * 0.92, side * 0.34 + u_zenith * 1.15, up * up * (3.0 - 2.0 * up)) * (u_fog.w * ao * dusk);
    vec3 sun = u_suncolor * (nl * lit * dusk);
    vec3 diffuse = sun + ambient;
    for (int i = 0; i < 2; ++i) {
        vec3 to = u_lightpos[i].xyz - v_pos;
        float reach = max(1.0 - dot(to, to) * u_lightpos[i].w * u_lightpos[i].w, 0.0);
        diffuse += u_lightcolor[i] * (reach * reach * (0.35 + 0.65 * max(dot(n, normalize(to)), 0.0)));
    }
    vec3 color = albedo * (1.0 - metal) * diffuse;

    vec3 r = reflect(-view, n);
    float facing = 1.0 - max(dot(n, view), 0.0), f2 = facing * facing;
    vec3 f0 = mix(vec3(0.04), albedo, metal);
    vec3 fresnel = f0 + (vec3(1.0) - f0) * (f2 * f2 * facing * gloss * gloss);
    vec3 mirror = r.y > 0.0 ? skyColor(r) : haze(r) * 0.8;
    mirror = min(mirror, vec3(5.0));
    color += fresnel * mix(ambient * 1.4, mirror * (0.35 + 0.65 * ao) * dusk, gloss);
    float power = exp2(3.0 + 7.0 * gloss);
    vec3 h = normalize(view + u_sundir);
    color += (f0 + 0.02) * sun * (pow(max(dot(n, h), 0.0), power) * (power * 0.04 + 0.32));

    color += mix(u_emit.rgb, u_emit.rgb * albedo, u_emit.a) * (max(mask.g - 0.06, 0.0) * 1.06 * u_tint.a);  // Below that is ETC1 noise.

    float f = fogAmount(v_pos) * u_params.y;
    f *= 1.0 - 0.25 * step(0.3, mask.g);
    color = mix(color, haze(-view), f);
    gl_FragColor = encodeScene(color, v_depth);
}
)";

static const char kDepthVertex[] = R"(
attribute vec3 a_pos;
uniform mat4 u_viewproj, u_model;
varying float v_z;
#ifdef SKINNED
attribute vec4 a_bones, a_weights;
uniform vec4 u_bones[63];
#endif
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
    v_z = gl_Position.z * 0.5 + 0.5;
}
)";

static const char kDepthFragment[] = R"(
varying float v_z;
void main() {
    vec4 c = fract(clamp(v_z, 0.0, 0.99999) * vec4(1.0, 255.0, 65025.0, 16581375.0));
    gl_FragColor = c - c.yzww * vec4(1.0 / 255.0, 1.0 / 255.0, 1.0 / 255.0, 0.0);
}
)";

// Sky at the far plane; u_corner holds the view rays of the screen axes.
static const char kSkyVertex[] = R"(
attribute vec2 a_pos;
uniform vec4 u_corner[3];
varying vec3 v_dir;
void main() {
    v_dir = u_corner[0].xyz * a_pos.x + u_corner[1].xyz * a_pos.y + u_corner[2].xyz;
    gl_Position = vec4(a_pos, 0.999999, 1.0);
}
)";

static const char kSkyFragment[] = R"(
uniform sampler2D u_tex, u_tex2;  // noise, planet
uniform vec4 u_planet[3];         // direction, right and up axes scaled to its angular size
varying vec3 v_dir;
void main() {
    vec3 dir = normalize(v_dir);
    float d = dot(dir, u_sundir);
    vec3 c = dir.y > 0.0 ? skyColor(dir) : haze(dir);
    // Ringed planet behind the haze.
    vec2 at = vec2(dot(dir, u_planet[1].xyz), dot(dir, u_planet[2].xyz)) + 0.5;
    if (dot(dir, u_planet[0].xyz) > 0.0 && at.x > 0.0 && at.x < 1.0 && at.y > 0.0 && at.y < 1.0) {
        vec3 planet = texture2D(u_tex2, vec2(at.x, 1.0 - at.y)).rgb;
        c += planet * planet * (0.85 * smoothstep(-0.02, 0.3, dir.y));
    }
    // Cirrus streaks.
    float q = clamp(dir.y, 0.02, 1.0) + 0.10;
    vec2 uv = vec2((dir.x * 150.0 - dir.z * 60.0) / q, (-dir.z * 36.0 - dir.x * 16.0) / q) / 1024.0;
    float cirrus = texture2D(u_tex, uv + u_encode.z * 0.0004).r;
    cirrus = clamp((cirrus - 0.5) * 2.6, 0.0, 1.0) * clamp(dir.y * 7.0, 0.0, 1.0) * clamp(1.25 - dir.y, 0.0, 1.0);
    float toward = max(d, 0.0);
    vec3 lit = vec3(1.0, 0.8, 0.62) * (0.55 + 0.75 * toward * toward);
    c = mix(c, lit, 0.55 * cirrus);
    c += vec3(1.0, 0.85, 0.6) * (30.0 * u_warm.w * smoothstep(0.99978, 0.99992, d));
    gl_FragColor = vec4(sqrt(clamp(c / 6.0, 0.0, 1.0)), 1.0);
}
)";

// The fogged floor below the cloud sprites.
static const char kFloorVertex[] = R"(
attribute vec2 a_pos;
uniform mat4 u_viewproj;
uniform vec4 u_params;  // centre x, z, height, half size
varying vec3 v_pos;
varying float v_depth;
void main() {
    v_pos = vec3(a_pos.x * u_params.w + u_params.x, u_params.z, a_pos.y * u_params.w + u_params.y);
    gl_Position = u_viewproj * vec4(v_pos, 1.0);
    v_depth = gl_Position.w;
}
)";

static const char kFloorFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_tint, u_emit;
varying vec3 v_pos;
varying float v_depth;
void main() {
    float n = texture2D(u_tex, v_pos.xz / 5200.0).g * 0.6 + texture2D(u_tex, v_pos.zx / 1900.0).g * 0.4;
    vec3 c = mix(u_emit.rgb, u_tint.rgb, smoothstep(0.25, 0.9, n));
    gl_FragColor = encodeScene(mix(c, haze(normalize(v_pos - u_eye)), fogAmount(v_pos)), v_depth);
}
)";

static const char kSpriteVertex[] = R"(
attribute vec3 a_pos;
attribute vec2 a_uv;
attribute vec4 a_color, a_extra;
uniform mat4 u_viewproj;
varying vec2 v_uv;
varying vec4 v_lit, v_shade;
varying vec3 v_pos;
void main() {
    v_uv = a_uv;
    v_lit = vec4(a_color.rgb * a_color.rgb * 6.0, a_color.a);
    v_shade = vec4(a_extra.rgb * a_extra.rgb * 6.0, a_extra.a);
    v_pos = a_pos;
    gl_Position = u_viewproj * vec4(a_pos, 1.0);
}
)";

static const char kSpriteFragment[] = R"(
uniform sampler2D u_tex, u_tex2;  // light amount, coverage
varying vec2 v_uv;
varying vec4 v_lit, v_shade;
varying vec3 v_pos;
void main() {
    float light = texture2D(u_tex, v_uv).g, cover = texture2D(u_tex2, v_uv).g * v_lit.a;
    light *= light;
    vec3 c = mix(v_shade.rgb, v_lit.rgb, light);
    // The two fireballs sit in the lower right of the atlas and run through a heat ramp.
    float fire = step(0.5, v_uv.x) * step(0.75, v_uv.y);
    vec3 heat = v_shade.rgb + v_lit.rgb * vec3(light, light * light, light * light * light) * 1.5;
    c = mix(c, heat, fire);
    c = mix(c, haze(normalize(v_pos - u_eye)), v_shade.a);
    gl_FragColor = vec4(sqrt(clamp(c / 6.0, 0.0, 1.0)), cover);
}
)";

static const char kGlowVertex[] = R"(
attribute vec3 a_pos;
attribute vec2 a_uv;
attribute vec4 a_color;
uniform mat4 u_viewproj;
varying vec2 v_uv;
varying vec3 v_color;
void main() {
    v_uv = a_uv;
    v_color = a_color.rgb;
    gl_Position = u_viewproj * vec4(a_pos, 1.0);
}
)";

static const char kGlowFragment[] = R"(
varying vec2 v_uv;
varying vec3 v_color;
void main() {
    float across = 1.0 - abs(v_uv.y * 2.0 - 1.0), k;
    if (v_uv.x < 1.5) {
        vec2 p = vec2(v_uv.x, v_uv.y) * 2.0 - 1.0;
        k = max(1.0 - length(p), 0.0);
        k *= k;
    } else if (v_uv.x < 3.5) {
        k = across * smoothstep(0.0, 1.0, v_uv.x - 2.0);
    } else {
        k = smoothstep(0.0, 0.7, across);
    }
    gl_FragColor = vec4(v_color * k, 0.0);
}
)";

// Energy dome: fresnel rim, hexagonal cells and a ripple from the point of impact.
static const char kShieldVertex[] = R"(
attribute vec3 a_pos;
uniform mat4 u_viewproj;
uniform vec4 u_params;  // centre, radius
varying vec3 v_pos, v_normal;
void main() {
    v_normal = a_pos;
    v_pos = u_params.xyz + a_pos * u_params.w;
    gl_Position = u_viewproj * vec4(v_pos, 1.0);
}
)";

static const char kShieldFragment[] = R"(
uniform vec4 u_tint, u_emit;  // hit point and level; colour
varying vec3 v_pos, v_normal;
float cells(vec2 p) {
    vec2 s = vec2(1.0, 1.7320508);
    vec2 a = mod(p, s) - s * 0.5, b = mod(p + s * 0.5, s) - s * 0.5;
    vec2 g = dot(a, a) < dot(b, b) ? a : b;
    g = abs(g);
    return max(dot(g, s * 0.5), g.x);
}
void main() {
    vec3 view = normalize(u_eye - v_pos);
    float rim = 1.0 - abs(dot(normalize(v_normal), view));
    float hex = smoothstep(0.42, 0.5, cells(vec2(atan(v_normal.z, v_normal.x) * 26.0, v_normal.y * 30.0)));
    float d = length(v_pos - u_tint.xyz);
    float wave = exp(-d * 0.0034) * (0.55 + 0.45 * sin(d * 0.03 - u_encode.z * 14.0));
    float k = rim * rim * rim * 0.09 + hex * (0.035 + 0.75 * wave) + wave * 0.12;
    k *= u_tint.w * smoothstep(-0.05, 0.08, v_normal.y);
    gl_FragColor = vec4(sqrt(clamp(u_emit.rgb * k / 6.0, 0.0, 1.0)), 0.0);
}
)";

static const char kQuadVertex[] = R"(
attribute vec2 a_pos;
varying vec2 v_uv;
void main() {
    v_uv = a_pos * 0.5 + 0.5;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

// 2x downsample; with a threshold it keeps what blooms.
static const char kDownsampleFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_screen, u_params;  // texel; exposure, threshold
varying vec2 v_uv;
vec3 fetch(vec2 uv) { vec3 c = texture2D(u_tex, uv).rgb; return c * c * 6.0; }
void main() {
    vec2 o = u_screen.xy;
    vec3 c = 0.25 * (fetch(v_uv + o) + fetch(v_uv - o) + fetch(v_uv + vec2(o.x, -o.y)) + fetch(v_uv + vec2(-o.x, o.y)));
    c = max(c * u_params.x - u_params.y, 0.0);
    gl_FragColor = vec4(sqrt(min(c / 6.0, 1.0)), 1.0);
}
)";

static const char kBlurFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_screen;  // step
varying vec2 v_uv;
vec3 fetch(vec2 uv) { vec3 c = texture2D(u_tex, uv).rgb; return c * c; }
void main() {
    vec3 c = fetch(v_uv) * 0.227;
    c += (fetch(v_uv + u_screen.xy * 1.385) + fetch(v_uv - u_screen.xy * 1.385)) * 0.316;
    c += (fetch(v_uv + u_screen.xy * 3.231) + fetch(v_uv - u_screen.xy * 3.231)) * 0.0703;
    gl_FragColor = vec4(sqrt(c), 1.0);
}
)";

// Light shafts: a radial blur towards the sun of whatever outshines the haze.
static const char kShaftFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_params;  // sun on screen, strength
varying vec2 v_uv;
void main() {
    vec2 delta = (u_params.xy - v_uv) * (0.85 / 24.0), at = v_uv;
    vec3 sum = vec3(0.0);
    float weight = 1.0;
    for (int i = 0; i < 24; ++i) {
        vec3 c = texture2D(u_tex, at).rgb;
        sum += min(c * c * 6.0, vec3(2.0)) * weight;
        weight *= 0.94;
        at += delta;
    }
    gl_FragColor = vec4(sqrt(min(sum * u_params.z / (24.0 * 6.0), 1.0)), 1.0);
}
)";

static const char kCompositeFragment[] = R"(
uniform sampler2D u_tex, u_tex2, u_tex3, u_shadow, u_shadow2;  // scene, near bloom, wide bloom, shafts, widest bloom
uniform mat4 u_reproject;                                      // clip space now to clip space of the last frame
uniform vec4 u_encode;   // near, log(far / near), time, aspect
uniform vec4 u_post0;    // exposure, bloom, motion blur, saturation
uniform vec4 u_post1;    // contrast, vignette, grain, fade
uniform vec4 u_post2;    // flash colour and amount
uniform vec4 u_params;   // projection z terms
varying vec2 v_uv;
vec3 decode(vec3 c) { return c * c * 6.0; }
vec3 curve(vec3 x) { return clamp(x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0); }
float hash(vec2 p) { vec3 q = fract(vec3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return fract((q.x + q.y) * q.z); }
void main() {
    vec4 scene = texture2D(u_tex, v_uv);
    vec3 c = decode(scene.rgb);
    // Camera motion blur from the depth in alpha.
    float depth = u_encode.x * exp(scene.a * u_encode.y);
    vec2 ndc = v_uv * 2.0 - 1.0;
    vec4 before = u_reproject * vec4(ndc * depth, u_params.x * -depth + u_params.y, depth);
    vec2 velocity = (ndc - before.xy / max(before.w, 0.01)) * (0.5 * u_post0.z);
    float speed = length(velocity);
    velocity *= min(1.0, 0.035 / max(speed, 1e-5));
    if (speed > 0.0012) {
        for (int i = 1; i < 6; ++i) c += decode(texture2D(u_tex, v_uv - velocity * (float(i) / 5.0)).rgb);
        c /= 6.0;
    }
    c = c * u_post0.x + decode(texture2D(u_shadow, v_uv).rgb);
    vec3 bloom = decode(texture2D(u_tex2, v_uv).rgb) + decode(texture2D(u_tex3, v_uv).rgb) + 0.9 * decode(texture2D(u_shadow2, v_uv).rgb);
    c += bloom * u_post0.y;
    c = mix(c, u_post2.rgb, u_post2.a);
    vec3 t = curve(c * 0.62);
    float l = dot(t, vec3(0.21, 0.72, 0.07));
    t = mix(vec3(l), t, u_post0.w);
    t *= mix(vec3(0.93, 0.985, 1.09), vec3(1.05, 1.0, 0.93), l);
    t = pow(clamp(t, 0.0, 1.0), vec3(1.0 / 2.2));
    t = clamp(0.5 + (t - 0.5) * u_post1.x, 0.0, 1.0);
    t *= 1.0 - u_post1.y * 0.5 * dot(ndc, ndc);
    t += (hash(gl_FragCoord.xy + fract(u_encode.z) * 311.0) - 0.5) * u_post1.z;
    t *= 1.0 - u_post1.w;
    gl_FragColor = vec4(t, dot(t, vec3(0.299, 0.587, 0.114)));
}
)";

// FXAA on the luma in alpha while scaling to the surface.
static const char kPresentFragment[] = R"(
uniform sampler2D u_tex;
uniform vec4 u_screen;  // source texel
varying vec2 v_uv;
void main() {
    vec2 o = u_screen.xy;
    vec4 m = texture2D(u_tex, v_uv);
    float nw = texture2D(u_tex, v_uv + vec2(-o.x, -o.y)).a, ne = texture2D(u_tex, v_uv + vec2(o.x, -o.y)).a;
    float sw = texture2D(u_tex, v_uv + vec2(-o.x, o.y)).a, se = texture2D(u_tex, v_uv + vec2(o.x, o.y)).a;
    float lo = min(m.a, min(min(nw, ne), min(sw, se))), hi = max(m.a, max(max(nw, ne), max(sw, se)));
    if (hi - lo < max(0.04, hi * 0.11)) {
        gl_FragColor = vec4(m.rgb, 1.0);
        return;
    }
    vec2 dir = vec2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));
    float reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);
    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), -8.0, 8.0) * o;
    vec3 a = 0.5 * (texture2D(u_tex, v_uv - dir * 0.166667).rgb + texture2D(u_tex, v_uv + dir * 0.166667).rgb);
    vec4 far0 = texture2D(u_tex, v_uv - dir * 0.5), far1 = texture2D(u_tex, v_uv + dir * 0.5);
    vec3 b = a * 0.5 + 0.25 * (far0.rgb + far1.rgb);
    float luma = dot(b, vec3(0.299, 0.587, 0.114));
    gl_FragColor = vec4(luma < lo || luma > hi ? a : b, 1.0);
}
)";

}  // namespace bench
