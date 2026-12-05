// Fixed-function emulation (S6, D61): interface shared by ff.vert and ff.frag. Features are chosen per
// pipeline with specialization constants (bit layouts mirror src/gl/ff.hpp); the driver folds them away.
// Semantics: glspec30 2.12 (transforms), 2.19 (lighting, color clamping, flatshading), 3.9 / 3.10 (texture
// environments), 3.11 (fog), 4.1.4 (alpha test).

// ---- specialization constants (src/gl/ff.hpp: kVs*, kTex*, kFs*, kEnv*) ----
layout(constant_id = 0) const uint VS = 0u;
layout(constant_id = 1) const uint TEX = 0u;
layout(constant_id = 2) const uint FS = 0u;
layout(constant_id = 3) const uint ENV0 = 0u;
layout(constant_id = 4) const uint ENV1 = 0u;
layout(constant_id = 5) const uint ENV2 = 0u;
layout(constant_id = 6) const uint ENV3 = 0u;

// ---- per-draw values (push constants, D62) ----
layout(push_constant) uniform Push {
    mat4 mv;         // modelview top
    vec4 color;      // current color
    vec4 normal_ref; // xyz current normal, w alpha-test reference
    vec4 tex0;       // current texture coordinates, unit 0
    vec4 tex1;       // unit 1
} pc;

// ---- blocks written to the frame arena when dirty (D62) ----
layout(set = 0, binding = 0, std140) uniform Xform {
    mat4 proj;       // pre-rotation * y flip * (z + w) / 2 * projection top
    mat4 texm[4];    // texture matrix tops
    vec4 tex2;       // current texture coordinates, units 2 and 3
    vec4 tex3;
    vec4 rot;        // pre-rotation 2x2, row-major (vk/prerotate.hpp)
    vec4 vp;         // logical viewport width, height; line width (D68)
} xf;

layout(set = 0, binding = 1, std140) uniform Env {
    vec4 light_amb[8];
    vec4 light_diff[8];
    vec4 light_pos[8];   // eye coordinates
    vec4 model_amb;
    vec4 mat_amb;        // front material (COLOR_MATERIAL tracking done on the CPU for current values)
    vec4 mat_diff;
    vec4 fog_color;
    vec4 fog;            // density, start, end, 1 / (end - start)
    vec4 env_color[4];
    vec4 env_scale[4];   // x RGB_SCALE, y ALPHA_SCALE
    vec4 eye_plane[16];  // unit * 4 + coord (s t r q), already p * M^-1 (2.12.4)
} env;

// Bit tests on the constants: with a literal bit these are specialization-constant expressions.
#define VS_BIT(b) ((VS & (1u << (b))) != 0u)
#define TEX_BIT(b) ((TEX & (1u << (b))) != 0u)
#define FS_BIT(b) ((FS & (1u << (b))) != 0u)

// VS bits
#define kVsLighting 0
#define kVsColorMaterial 1
#define kVsCmAmbientOnly 2
#define kVsNormalize 3
#define kVsRescale 4
#define kVsLight0 8          // + i, i < 8
#define kVsHasNormal 16
#define kVsHasColor 17
#define kVsHasTex0 18        // + unit
#define kVsColor3 22         // 3-component color read through a 4-component format: alpha = 1
// TEX bits
#define kTexGen0 0           // + unit * 4 + coord
#define kTexUnit0 16         // + unit: texturing enabled
// FS bits
#define kFsUnit0 0           // + unit
#define kFsFog 4
#define kFsFogMode 5         // 2 bits: 0 LINEAR, 1 EXP, 2 EXP2
#define kFsAlphaFunc 7       // 3 bits: func - GL_NEVER (ALWAYS = no test)
#define kFsFlat 10
#define kFsLogicEmu 11       // D67: output 1, the blend does the rest
