#version 450
// Fixed-function fragment stage (S6, D61): texture environments (glspec30 3.9.13: tables 3.24 and 3.26 /
// 3.27 for COMBINE, with the sources and operands 1.12.2 sends), texture application (3.9.17), fog (3.11,
// D65), alpha test (4.1.4), logic-op emulation (D67).
#include "ff_common.glsl"

layout(set = 1, binding = 0) uniform sampler2D tex[4];  // D70

layout(location = 0) in vec4 v_color;
layout(location = 1) flat in vec4 v_color_flat;
layout(location = 2) in vec4 v_tex0;
layout(location = 3) in vec4 v_tex1;
layout(location = 4) in vec4 v_tex2;
layout(location = 5) in vec4 v_tex3;
layout(location = 6) in float v_ze;

layout(location = 0) out vec4 o_color;

// ENV bit layout (src/gl/ff.hpp): [0,2) mode 0 MODULATE 1 REPLACE 2 COMBINE; [2,4) COMBINE_RGB and
// [4,6) COMBINE_ALPHA 0 REPLACE 1 MODULATE 2 INTERPOLATE; [6,15) SRCn_RGB and [15,24) SRCn_ALPHA, 3 bits
// each: 0 TEXTURE 1 TEXTURE0 2 TEXTURE1 3 CONSTANT 4 PRIMARY_COLOR 5 PREVIOUS; [24,27) OPERANDn_RGB
// 0 SRC_COLOR 1 SRC_ALPHA (OPERANDn_ALPHA is always SRC_ALPHA).
uint field(uint e, uint at, uint bits) { return (e >> at) & ((1u << bits) - 1u); }

vec4 source(uint s, vec4 t, vec4 t0, vec4 t1, vec4 c, vec4 primary, vec4 prev) {
    switch (s) {
        case 0u: return t;
        case 1u: return t0;
        case 2u: return t1;
        case 3u: return c;
        case 4u: return primary;
        default: return prev;
    }
}

vec4 stage(uint e, int u, vec4 t, vec4 t0, vec4 t1, vec4 primary, vec4 prev) {
    uint mode = field(e, 0u, 2u);
    if (mode == 0u) return prev * t;  // MODULATE (RGBA texture: Cf Ct, Af At)
    if (mode == 1u) return t;         // REPLACE
    vec4 c = env.env_color[u];
    vec3 a_rgb[3];
    float a_a[3];
    for (uint i = 0u; i < 3u; ++i) {
        vec4 rs = source(field(e, 6u + 3u * i, 3u), t, t0, t1, c, primary, prev);
        vec4 as = source(field(e, 15u + 3u * i, 3u), t, t0, t1, c, primary, prev);
        a_rgb[i] = field(e, 24u + i, 1u) == 0u ? rs.rgb : vec3(rs.a);
        a_a[i] = as.a;
    }
    vec3 rgb;
    switch (field(e, 2u, 2u)) {
        case 0u: rgb = a_rgb[0]; break;
        case 1u: rgb = a_rgb[0] * a_rgb[1]; break;
        default: rgb = a_rgb[0] * a_rgb[2] + a_rgb[1] * (vec3(1.0) - a_rgb[2]); break;
    }
    float a;
    switch (field(e, 4u, 2u)) {
        case 0u: a = a_a[0]; break;
        case 1u: a = a_a[0] * a_a[1]; break;
        default: a = a_a[0] * a_a[2] + a_a[1] * (1.0 - a_a[2]); break;
    }
    vec2 sc = env.env_scale[u].xy;
    return clamp(vec4(rgb * sc.x, a * sc.y), 0.0, 1.0);
}

bool alpha_pass(float a, float ref) {
    switch ((FS >> kFsAlphaFunc) & 7u) {
        case 0u: return false;     // NEVER
        case 1u: return a < ref;   // LESS
        case 2u: return a == ref;  // EQUAL
        case 3u: return a <= ref;  // LEQUAL
        case 4u: return a > ref;   // GREATER
        case 5u: return a != ref;  // NOTEQUAL
        case 6u: return a >= ref;  // GEQUAL
        default: return true;      // ALWAYS
    }
}

void main() {
    vec4 primary = FS_BIT(kFsFlat) ? v_color_flat : v_color;
    // Texture lookups (2D, projective: s/q, t/q). Units without TEXTURE_2D are skipped (3.9.17).
    vec4 t0 = FS_BIT(kFsUnit0 + 0) ? textureProj(tex[0], v_tex0) : vec4(1.0);
    vec4 t1 = FS_BIT(kFsUnit0 + 1) ? textureProj(tex[1], v_tex1) : vec4(1.0);
    vec4 t2 = FS_BIT(kFsUnit0 + 2) ? textureProj(tex[2], v_tex2) : vec4(1.0);
    vec4 t3 = FS_BIT(kFsUnit0 + 3) ? textureProj(tex[3], v_tex3) : vec4(1.0);
    vec4 c = primary;
    if (FS_BIT(kFsUnit0 + 0)) c = stage(ENV0, 0, t0, t0, t1, primary, c);
    if (FS_BIT(kFsUnit0 + 1)) c = stage(ENV1, 1, t1, t0, t1, primary, c);
    if (FS_BIT(kFsUnit0 + 2)) c = stage(ENV2, 2, t2, t0, t1, primary, c);
    if (FS_BIT(kFsUnit0 + 3)) c = stage(ENV3, 3, t3, t0, t1, primary, c);
    if (FS_BIT(kFsFog)) {  // D65: c = |ze|, f per fragment, clamped to [0, 1]
        float z = abs(v_ze);
        uint mode = (FS >> kFsFogMode) & 3u;
        float f;
        if (mode == 0u) f = (env.fog.z - z) * env.fog.w;
        else if (mode == 1u) f = exp(-env.fog.x * z);
        else f = exp(-(env.fog.x * z) * (env.fog.x * z));
        f = clamp(f, 0.0, 1.0);
        c.rgb = mix(env.fog_color.rgb, c.rgb, f);  // f Cr + (1 - f) Cf
    }
    if (!alpha_pass(c.a, pc.normal_ref.w)) discard;
    o_color = FS_BIT(kFsLogicEmu) ? vec4(1.0) : c;
}
