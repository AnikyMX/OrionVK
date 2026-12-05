#version 450
// Fixed-function vertex stage (S6, D61). Built twice: plain (one vertex per GL vertex) and with -DWIDE
// (D68: one 6-vertex instance per line segment, endpoints A and B read through INSTANCE-rate bindings,
// expanded to a GL aliased wide line, glspec30 3.5.2).
#include "ff_common.glsl"

#ifndef WIDE
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec3 in_normal;
layout(location = 2) in vec4 in_color;
layout(location = 3) in vec4 in_tex0;
layout(location = 4) in vec4 in_tex1;
layout(location = 5) in vec4 in_tex2;
layout(location = 6) in vec4 in_tex3;
#else
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec3 a_normal;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec4 a_tex0;
layout(location = 4) in vec4 a_tex1;
layout(location = 5) in vec4 a_tex2;
layout(location = 6) in vec4 a_tex3;
layout(location = 7) in vec4 b_pos;
layout(location = 8) in vec3 b_normal;
layout(location = 9) in vec4 b_color;
layout(location = 10) in vec4 b_tex0;
layout(location = 11) in vec4 b_tex1;
layout(location = 12) in vec4 b_tex2;
layout(location = 13) in vec4 b_tex3;
#endif

layout(location = 0) out vec4 v_color;
layout(location = 1) flat out vec4 v_color_flat;
layout(location = 2) out vec4 v_tex0;
layout(location = 3) out vec4 v_tex1;
layout(location = 4) out vec4 v_tex2;
layout(location = 5) out vec4 v_tex3;
layout(location = 6) out float v_ze;

struct V {
    vec4 clip;
    vec4 color;
    vec4 tex[4];
    float ze;
};

// glspec30 2.19.1 (lighting) with the state 1.12.2 can reach: no specular term (material specular is
// (0,0,0,1) and no glMaterial entry point exists), no emission, one-sided, attenuation and spot factors 1.
vec4 light(vec4 eye, vec3 n_obj, vec4 color) {
    mat3 inv = inverse(mat3(pc.mv));
    vec3 n = n_obj * inv;  // n' = n M^-1 (2.12.3)
    if (VS_BIT(kVsNormalize)) {
        n = normalize(n);
    } else if (VS_BIT(kVsRescale)) {
        n *= inversesqrt(inv[0][2] * inv[0][2] + inv[1][2] * inv[1][2] + inv[2][2] * inv[2][2]);
    }
    vec4 acm = env.mat_amb;
    vec4 dcm = env.mat_diff;
    if (VS_BIT(kVsColorMaterial)) {  // 2.19.3: the tracked material colors follow the vertex color
        acm = color;
        if (!VS_BIT(kVsCmAmbientOnly)) dcm = color;
    }
    vec3 c = acm.rgb * env.model_amb.rgb;
    for (int i = 0; i < 8; ++i) {
        if ((VS & (1u << (kVsLight0 + i))) == 0u) continue;
        vec4 p = env.light_pos[i];
        vec3 vp = p.w == 0.0 ? normalize(p.xyz) : normalize(p.xyz / p.w - eye.xyz / eye.w);
        c += acm.rgb * env.light_amb[i].rgb + max(dot(n, vp), 0.0) * dcm.rgb * env.light_diff[i].rgb;
    }
    return vec4(c, dcm.a);
}

vec4 texcoord(int u, vec4 tc, vec4 eye) {
    for (int c = 0; c < 4; ++c)
        if ((TEX & (1u << (kTexGen0 + u * 4 + c))) != 0u) tc[c] = dot(env.eye_plane[u * 4 + c], eye);  // EYE_LINEAR
    return xf.texm[u] * tc;
}

V process(vec4 pos, vec3 normal, vec4 color, vec4 t0, vec4 t1, vec4 t2, vec4 t3) {
    V o;
    vec4 eye = pc.mv * pos;
    o.clip = xf.proj * eye;
    o.ze = eye.z;
    vec4 c = VS_BIT(kVsHasColor) ? color : pc.color;
    if (VS_BIT(kVsColor3)) c.a = 1.0;
    if (VS_BIT(kVsLighting)) c = light(eye, VS_BIT(kVsHasNormal) ? normal : pc.normal_ref.xyz, c);
    o.color = clamp(c, 0.0, 1.0);  // 2.19.6
    o.tex[0] = TEX_BIT(kTexUnit0 + 0) ? texcoord(0, VS_BIT(kVsHasTex0 + 0) ? t0 : pc.tex0, eye) : vec4(0.0);
    o.tex[1] = TEX_BIT(kTexUnit0 + 1) ? texcoord(1, VS_BIT(kVsHasTex0 + 1) ? t1 : pc.tex1, eye) : vec4(0.0);
    o.tex[2] = TEX_BIT(kTexUnit0 + 2) ? texcoord(2, VS_BIT(kVsHasTex0 + 2) ? t2 : xf.tex2, eye) : vec4(0.0);
    o.tex[3] = TEX_BIT(kTexUnit0 + 3) ? texcoord(3, VS_BIT(kVsHasTex0 + 3) ? t3 : xf.tex3, eye) : vec4(0.0);
    return o;
}

void main() {
#ifndef WIDE
    V o = process(in_pos, in_normal, in_color, in_tex0, in_tex1, in_tex2, in_tex3);
    v_color_flat = o.color;  // Vulkan's provoking vertex is the first (D64)
#else
    V a = process(a_pos, a_normal, a_color, a_tex0, a_tex1, a_tex2, a_tex3);
    V b = process(b_pos, b_normal, b_color, b_tex0, b_tex1, b_tex2, b_tex3);
    // Corners: 0 A-, 1 A+, 2 B-, 3 B-, 4 A+, 5 B+ (two triangles).
    int k = gl_VertexIndex;
    bool at_b = k == 2 || k == 3 || k == 5;
    float side = (k == 1 || k == 4 || k == 5) ? 1.0 : -1.0;
    V o = at_b ? b : a;
    // Major axis in GL window coordinates (logical, before pre-rotation: R^T undoes it).
    vec2 na = a.clip.xy / a.clip.w, nb = b.clip.xy / b.clip.w;
    vec2 d = nb - na;
    vec2 dl = vec2(xf.rot.x * d.x + xf.rot.z * d.y, xf.rot.y * d.x + xf.rot.w * d.y);
    bool x_major = abs(dl.x * xf.vp.x) >= abs(dl.y * xf.vp.y);
    // Half the width in NDC along the minor axis: w / 2 pixels = w / size.
    vec2 off = x_major ? vec2(0.0, xf.vp.z / xf.vp.y) : vec2(xf.vp.z / xf.vp.x, 0.0);
    off *= side;
    vec2 r = vec2(xf.rot.x * off.x + xf.rot.y * off.y, xf.rot.z * off.x + xf.rot.w * off.y);
    o.clip.xy += r * o.clip.w;
    v_color_flat = b.color;  // 2.19.7: a segment is flatshaded with its second vertex
#endif
    gl_Position = o.clip;
    v_color = o.color;
    v_tex0 = o.tex[0];
    v_tex1 = o.tex[1];
    v_tex2 = o.tex[2];
    v_tex3 = o.tex[3];
    v_ze = o.ze;
}
