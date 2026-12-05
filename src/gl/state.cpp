// GL state setters (S4). Accepted enum values are the ones 1.12.2 can pass
// (docs/gl_args_1.12.2.txt, tools/gl_args.py) that GL 3.0 also accepts for that parameter; anything
// else is GL_INVALID_ENUM and the call has no effect (D42). Initial values: glspec30 chapter 6.
#include "gl/entry.hpp"

namespace orionvk::gl {

State* cur = nullptr;
DeviceInfo device{};

void set_error(State& s, GLenum e, [[maybe_unused]] const char* fn) {
    if (s.error == GL_NO_ERROR) s.error = e;
#if ORIONVK_VK_DEBUG
    static bool logged[5];
    const unsigned i = e - GL_INVALID_ENUM;
    if (i < 5 && !logged[i]) {
        logged[i] = true;
        ORIONVK_LOGW("GL error 0x%04X first raised by %s", e, fn);
    }
#endif
}

namespace {

constexpr std::uint32_t cap_bit(int c) { return 1u << c; }

void set_v4(float (&d)[4], float a, float b, float c, float e) {
    d[0] = a;
    d[1] = b;
    d[2] = c;
    d[3] = e;
}

}  // namespace

void init_state(State& s) {
    std::memset(&s, 0, sizeof s);
    s.dirty = ~0u;
    s.matrix_mode = GL_MODELVIEW;
    // Rasterization / per-fragment (6.2 tables)
    Raster& r = s.raster;
    r.cull_mode = GL_BACK;
    r.polygon_mode[0] = r.polygon_mode[1] = GL_FILL;
    r.line_width = 1.f;
    r.color_mask = 0xF;
    r.logic_op = GL_COPY;
    r.blend_src_rgb = r.blend_src_alpha = GL_ONE;
    r.blend_dst_rgb = r.blend_dst_alpha = GL_ZERO;
    r.blend_equation = GL_FUNC_ADD;
    r.depth_func = GL_LESS;
    r.depth_mask = true;
    r.alpha_func = GL_ALWAYS;
    r.shade_model = GL_SMOOTH;
    // Fog
    s.fog.mode = GL_EXP;
    s.fog.density = 1.f;
    s.fog.end = 1.f;
    // Lighting (table 2.11 + 6.2)
    Lighting& l = s.lighting;
    for (int i = 0; i < kLights; ++i) {
        Light& li = l.light[i];
        set_v4(li.ambient, 0, 0, 0, 1);
        const float d = i == 0 ? 1.f : 0.f;
        set_v4(li.diffuse, d, d, d, 1);
        set_v4(li.specular, d, d, d, 1);
        set_v4(li.position, 0, 0, 1, 0);
    }
    set_v4(l.model_ambient, 0.2f, 0.2f, 0.2f, 1);
    l.cm_face = GL_FRONT_AND_BACK;
    l.cm_mode = GL_AMBIENT_AND_DIFFUSE;
    for (int f = 0; f < 2; ++f) {
        set_v4(l.mat_ambient[f], 0.2f, 0.2f, 0.2f, 1);
        set_v4(l.mat_diffuse[f], 0.8f, 0.8f, 0.8f, 1);
    }
    // Texture units
    for (Unit& u : s.unit) {
        TexEnv& e = u.env;
        e.mode = GL_MODULATE;
        e.combine_rgb = e.combine_alpha = GL_MODULATE;
        e.src_rgb[0] = e.src_alpha[0] = GL_TEXTURE;
        e.src_rgb[1] = e.src_alpha[1] = GL_PREVIOUS;
        e.src_rgb[2] = e.src_alpha[2] = GL_CONSTANT;
        e.op_rgb[0] = e.op_rgb[1] = GL_SRC_COLOR;
        e.op_rgb[2] = GL_SRC_ALPHA;
        e.op_alpha[0] = e.op_alpha[1] = e.op_alpha[2] = GL_SRC_ALPHA;
        e.rgb_scale = e.alpha_scale = 1.f;
        for (int c = 0; c < 4; ++c) u.gen_mode[c] = GL_EYE_LINEAR;
        u.eye_plane[0][0] = 1.f;  // s: (1,0,0,0), t: (0,1,0,0), r, q: 0 (2.12.4)
        u.eye_plane[1][1] = 1.f;
        mat_identity(u.tex_stack[0]);
        set_v4(u.texcoord, 0, 0, 0, 1);
    }
    mat_identity(s.modelview[0]);
    mat_identity(s.projection[0]);
    s.clear_depth = 1.0;
    s.unpack_alignment = s.pack_alignment = 4;
    set_v4(s.color, 1, 1, 1, 1);
    s.normal[2] = 1.f;
    // Vertex arrays (glspec30 tables 6.7/6.8): size 4 (normal 3), FLOAT, stride 0, pointer 0.
    for (ArrayPointer& a : s.arrays) {
        a.size = 4;
        a.type = GL_FLOAT;
    }
    s.arrays[kArrayNormal].size = 3;
}

void on_make_current(State& s, std::int32_t width, std::int32_t height) {
    if (s.viewport_set) return;
    s.viewport_set = true;
    s.viewport[2] = width;
    s.viewport[3] = height;
    s.dirty |= kDirtyViewport;
}

namespace {

// 2.19.3: while COLOR_MATERIAL is enabled the selected material colors track the current color.
[[gnu::noinline]] void track_color_slow(State& s) {
    Lighting& l = s.lighting;
    const int f0 = l.cm_face == GL_BACK ? 1 : 0;
    const int f1 = l.cm_face == GL_FRONT ? 0 : 1;
    for (int f = f0; f <= f1; ++f) {
        set4(s, l.mat_ambient[f], s.color, kDirtyLighting);
        if (l.cm_mode == GL_AMBIENT_AND_DIFFUSE) set4(s, l.mat_diffuse[f], s.color, kDirtyLighting);
    }
}
[[gnu::always_inline]] inline void track_color(State& s) {
    if (s.enables & cap_bit(kCapColorMaterial)) track_color_slow(s);
}

// Returns false for a cap outside the verified set.
[[gnu::always_inline]] inline bool set_cap(State& s, GLenum cap, bool on) {
    int bit;
    switch (cap) {
        case GL_CULL_FACE: bit = kCapCullFace; break;
        case GL_LIGHTING: bit = kCapLighting; break;
        case GL_COLOR_MATERIAL: bit = kCapColorMaterial; break;
        case GL_FOG: bit = kCapFog; break;
        case GL_DEPTH_TEST: bit = kCapDepthTest; break;
        case GL_NORMALIZE: bit = kCapNormalize; break;
        case GL_ALPHA_TEST: bit = kCapAlphaTest; break;
        case GL_BLEND: bit = kCapBlend; break;
        case GL_COLOR_LOGIC_OP: bit = kCapColorLogicOp; break;
        case GL_POLYGON_OFFSET_LINE: bit = kCapPolygonOffsetLine; break;
        case GL_POLYGON_OFFSET_FILL: bit = kCapPolygonOffsetFill; break;
        case GL_RESCALE_NORMAL: bit = kCapRescaleNormal; break;
        case GL_TEXTURE_2D:
        case GL_TEXTURE_GEN_S:
        case GL_TEXTURE_GEN_T:
        case GL_TEXTURE_GEN_R:
        case GL_TEXTURE_GEN_Q: {
            const std::uint8_t ub = cap == GL_TEXTURE_2D ? std::uint8_t(kUnitTexture2D)
                                                         : std::uint8_t(kUnitGenS << (cap - GL_TEXTURE_GEN_S));
            Unit& u = s.unit[s.active_unit];
            set(s, u.enables, std::uint8_t(on ? u.enables | ub : u.enables & ~ub), kDirtyEnable);
            return true;
        }
        default:
            if (cap - GL_LIGHT0 >= unsigned(kLights)) return false;
            bit = kCapLight0 + int(cap - GL_LIGHT0);
    }
    set(s, s.enables, on ? s.enables | cap_bit(bit) : s.enables & ~cap_bit(bit), kDirtyEnable);
    if (bit == kCapColorMaterial && on) track_color(s);
    return true;
}

bool client_bit(const State& s, GLenum array, std::uint8_t& bit) {
    switch (array) {
        case GL_VERTEX_ARRAY: bit = kClientVertex; return true;
        case GL_NORMAL_ARRAY: bit = kClientNormal; return true;
        case GL_COLOR_ARRAY: bit = kClientColor; return true;
        case GL_TEXTURE_COORD_ARRAY: bit = std::uint8_t(kClientTexCoord0 << s.client_active_unit); return true;
        default: return false;
    }
}

bool unit_index(GLenum texture, std::uint8_t& out) {
    const GLenum u = texture - GL_TEXTURE0;
    if (u >= unsigned(kUnits)) return false;  // D41
    out = std::uint8_t(u);
    return true;
}

bool is_blend_factor(GLenum f, bool src) {
    switch (f) {
        case GL_ZERO:
        case GL_ONE:
        case GL_SRC_COLOR:
        case GL_ONE_MINUS_SRC_COLOR:
        case GL_SRC_ALPHA:
        case GL_ONE_MINUS_SRC_ALPHA:
        case GL_DST_ALPHA:
        case GL_ONE_MINUS_DST_ALPHA:
        case GL_DST_COLOR:
        case GL_ONE_MINUS_DST_COLOR:
        case GL_CONSTANT_COLOR:
        case GL_ONE_MINUS_CONSTANT_COLOR:
        case GL_CONSTANT_ALPHA:
        case GL_ONE_MINUS_CONSTANT_ALPHA: return true;
        case GL_SRC_ALPHA_SATURATE: return src;  // source only (1.12.2 never passes it as dst)
        default: return false;
    }
}

bool is_depth_func(GLenum f) {
    switch (f) {
        case GL_LESS:
        case GL_EQUAL:
        case GL_LEQUAL:
        case GL_GREATER:
        case GL_GEQUAL:
        case GL_ALWAYS: return true;
        default: return false;
    }
}

bool light_index(GLenum light, int& out) {
    if (light - GL_LIGHT0 >= unsigned(kLights)) return false;
    out = int(light - GL_LIGHT0);
    return true;
}

}  // namespace
}  // namespace orionvk::gl

using namespace orionvk::gl;

// ---- enables ------------------------------------------------------------------------------------
ORIONVK_GL_API void glEnable(GLenum cap) {
    State& s = ORIONVK_GL_CTX();
    if (!set_cap(s, cap, true)) ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
}

ORIONVK_GL_API void glDisable(GLenum cap) {
    State& s = ORIONVK_GL_CTX();
    if (!set_cap(s, cap, false)) ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
}

ORIONVK_GL_API void glEnableClientState(GLenum array) {
    State& s = ORIONVK_GL_CTX();
    std::uint8_t b;
    if (!client_bit(s, array, b)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.client, std::uint8_t(s.client | b), kDirtyClient);
}

ORIONVK_GL_API void glDisableClientState(GLenum array) {
    State& s = ORIONVK_GL_CTX();
    std::uint8_t b;
    if (!client_bit(s, array, b)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.client, std::uint8_t(s.client & ~b), kDirtyClient);
}

ORIONVK_GL_API void glActiveTexture(GLenum texture) {
    State& s = ORIONVK_GL_CTX();
    if (!unit_index(texture, s.active_unit)) ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);  // e.g. bus$q$1: 0
}

ORIONVK_GL_API void glClientActiveTexture(GLenum texture) {
    State& s = ORIONVK_GL_CTX();
    if (!unit_index(texture, s.client_active_unit)) ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
}

// ---- per-fragment -------------------------------------------------------------------------------
ORIONVK_GL_API void glAlphaFunc(GLenum func, GLfloat ref) {
    State& s = ORIONVK_GL_CTX();
    if (func != GL_GREATER && func != GL_ALWAYS) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.raster.alpha_func, func, kDirtyAlpha);
    set(s, s.raster.alpha_ref, clamp01(ref), kDirtyAlpha);  // clampf (glspec30 table 2.2)
}

ORIONVK_GL_API void glBlendFunc(GLenum sfactor, GLenum dfactor) {
    State& s = ORIONVK_GL_CTX();
    if (!is_blend_factor(sfactor, true) || !is_blend_factor(dfactor, false))
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);  // ccv.a parses an unknown JSON factor as -1
    Raster& r = s.raster;
    set(s, r.blend_src_rgb, sfactor, kDirtyBlend);
    set(s, r.blend_src_alpha, sfactor, kDirtyBlend);
    set(s, r.blend_dst_rgb, dfactor, kDirtyBlend);
    set(s, r.blend_dst_alpha, dfactor, kDirtyBlend);
}

ORIONVK_GL_API void glBlendFuncSeparate(GLenum src_rgb, GLenum dst_rgb, GLenum src_alpha, GLenum dst_alpha) {
    State& s = ORIONVK_GL_CTX();
    if (!is_blend_factor(src_rgb, true) || !is_blend_factor(dst_rgb, false) ||
        !is_blend_factor(src_alpha, true) || !is_blend_factor(dst_alpha, false))
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Raster& r = s.raster;
    set(s, r.blend_src_rgb, src_rgb, kDirtyBlend);
    set(s, r.blend_dst_rgb, dst_rgb, kDirtyBlend);
    set(s, r.blend_src_alpha, src_alpha, kDirtyBlend);
    set(s, r.blend_dst_alpha, dst_alpha, kDirtyBlend);
}

ORIONVK_GL_API void glBlendEquation(GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    switch (mode) {
        case GL_FUNC_ADD:
        case GL_MIN:
        case GL_MAX:
        case GL_FUNC_SUBTRACT:
        case GL_FUNC_REVERSE_SUBTRACT: set(s, s.raster.blend_equation, mode, kDirtyBlend); return;
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}

ORIONVK_GL_API void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    State& s = ORIONVK_GL_CTX();
    const auto m = std::uint8_t((r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0));
    set(s, s.raster.color_mask, m, kDirtyRaster);
}

ORIONVK_GL_API void glDepthFunc(GLenum func) {
    State& s = ORIONVK_GL_CTX();
    if (!is_depth_func(func)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.raster.depth_func, func, kDirtyDepth);
}

ORIONVK_GL_API void glDepthMask(GLboolean flag) {
    State& s = ORIONVK_GL_CTX();
    set(s, s.raster.depth_mask, flag != 0, kDirtyDepth);
}

ORIONVK_GL_API void glLogicOp(GLenum opcode) {
    State& s = ORIONVK_GL_CTX();
    if (opcode - GL_CLEAR > GL_SET - GL_CLEAR) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.raster.logic_op, opcode, kDirtyRaster);
}

// ---- rasterization ------------------------------------------------------------------------------
ORIONVK_GL_API void glCullFace(GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if (mode != GL_FRONT && mode != GL_BACK && mode != GL_FRONT_AND_BACK) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.raster.cull_mode, mode, kDirtyRaster);
}

ORIONVK_GL_API void glPolygonMode(GLenum face, GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if ((face != GL_FRONT && face != GL_BACK) || mode != GL_FILL) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.raster.polygon_mode[face == GL_BACK ? 1 : 0], mode, kDirtyRaster);
}

ORIONVK_GL_API void glPolygonOffset(GLfloat factor, GLfloat units) {
    State& s = ORIONVK_GL_CTX();
    set(s, s.raster.offset_factor, factor, kDirtyRaster);
    set(s, s.raster.offset_units, units, kDirtyRaster);
}

ORIONVK_GL_API void glLineWidth(GLfloat width) {
    State& s = ORIONVK_GL_CTX();
    set(s, s.raster.line_width, width, kDirtyRaster);
}

ORIONVK_GL_API void glShadeModel(GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if (mode != GL_FLAT && mode != GL_SMOOTH) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.raster.shade_model, mode, kDirtyShade);
}

// ---- fog ----------------------------------------------------------------------------------------
ORIONVK_GL_API void glFogf(GLenum pname, GLfloat param) {
    State& s = ORIONVK_GL_CTX();
    switch (pname) {
        case GL_FOG_DENSITY: set(s, s.fog.density, param, kDirtyFog); return;
        case GL_FOG_START: set(s, s.fog.start, param, kDirtyFog); return;
        case GL_FOG_END: set(s, s.fog.end, param, kDirtyFog); return;
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}

ORIONVK_GL_API void glFogi(GLenum pname, GLint param) {
    State& s = ORIONVK_GL_CTX();
    // FOG_DISTANCE_MODE_NV (0x855A) is reachable only with GL_NV_fog_distance, never advertised (D11).
    const auto mode = GLenum(param);
    if (pname != GL_FOG_MODE || (mode != GL_EXP && mode != GL_EXP2 && mode != GL_LINEAR))
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.fog.mode, mode, kDirtyFog);
}

ORIONVK_GL_API void glFogfv(GLenum pname, const GLfloat* params) {
    State& s = ORIONVK_GL_CTX();
    if (pname != GL_FOG_COLOR) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set4(s, s.fog.color, params, kDirtyFog);
}

// ---- lighting -----------------------------------------------------------------------------------
ORIONVK_GL_API void glLightfv(GLenum light, GLenum pname, const GLfloat* params) {
    State& s = ORIONVK_GL_CTX();
    int i;
    if (!light_index(light, i)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Light& l = s.lighting.light[i];
    switch (pname) {
        case GL_AMBIENT: set4(s, l.ambient, params, kDirtyLighting); return;
        case GL_DIFFUSE: set4(s, l.diffuse, params, kDirtyLighting); return;
        case GL_SPECULAR: set4(s, l.specular, params, kDirtyLighting); return;
        case GL_POSITION: {  // 2.19.1: transformed by the modelview matrix when specified
            float eye[4];
            mat_xform(eye, modelview_top(s), params);
            set4(s, l.position, eye, kDirtyLighting);
            return;
        }
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}

ORIONVK_GL_API void glLightModelfv(GLenum pname, const GLfloat* params) {
    State& s = ORIONVK_GL_CTX();
    if (pname != GL_LIGHT_MODEL_AMBIENT) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set4(s, s.lighting.model_ambient, params, kDirtyLighting);
}

ORIONVK_GL_API void glColorMaterial(GLenum face, GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if ((face != GL_FRONT && face != GL_FRONT_AND_BACK) || (mode != GL_AMBIENT && mode != GL_AMBIENT_AND_DIFFUSE))
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.lighting.cm_face, face, kDirtyLighting);
    set(s, s.lighting.cm_mode, mode, kDirtyLighting);
    track_color(s);
}

// ---- texture environment / coordinate generation ------------------------------------------------
namespace {

bool is_combine(GLenum v) { return v == GL_REPLACE || v == GL_MODULATE || v == GL_INTERPOLATE; }
bool is_source(GLenum v) {
    return v == GL_TEXTURE || v == GL_TEXTURE0 || v == GL_TEXTURE1 || v == GL_CONSTANT ||
           v == GL_PRIMARY_COLOR || v == GL_PREVIOUS;
}

}  // namespace

ORIONVK_GL_API void glTexEnvi(GLenum target, GLenum pname, GLint param) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_ENV) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    TexEnv& e = s.unit[s.active_unit].env;
    const auto v = GLenum(param);
    GLenum* field = nullptr;
    bool ok = false;
    switch (pname) {
        case GL_TEXTURE_ENV_MODE: field = &e.mode; ok = v == GL_MODULATE || v == GL_REPLACE || v == GL_COMBINE; break;
        case GL_COMBINE_RGB: field = &e.combine_rgb; ok = is_combine(v); break;
        case GL_COMBINE_ALPHA: field = &e.combine_alpha; ok = is_combine(v); break;
        case GL_SRC0_RGB:
        case GL_SRC1_RGB:
        case GL_SRC2_RGB: field = &e.src_rgb[pname - GL_SRC0_RGB]; ok = is_source(v); break;
        case GL_SRC0_ALPHA:
        case GL_SRC1_ALPHA:
        case GL_SRC2_ALPHA: field = &e.src_alpha[pname - GL_SRC0_ALPHA]; ok = is_source(v); break;
        case GL_OPERAND0_RGB:
        case GL_OPERAND1_RGB:
        case GL_OPERAND2_RGB: field = &e.op_rgb[pname - GL_OPERAND0_RGB]; ok = v == GL_SRC_COLOR || v == GL_SRC_ALPHA; break;
        case GL_OPERAND0_ALPHA:
        case GL_OPERAND1_ALPHA:
        case GL_OPERAND2_ALPHA: field = &e.op_alpha[pname - GL_OPERAND0_ALPHA]; ok = v == GL_SRC_ALPHA; break;
        default: break;
    }
    if (!ok) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, *field, v, kDirtyTexEnv);
}

ORIONVK_GL_API void glTexEnvf(GLenum target, GLenum pname, GLfloat param) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_ENV) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    TexEnv& e = s.unit[s.active_unit].env;
    switch (pname) {
        case GL_RGB_SCALE: set(s, e.rgb_scale, param, kDirtyTexEnv); return;
        case GL_ALPHA_SCALE: set(s, e.alpha_scale, param, kDirtyTexEnv); return;
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}

ORIONVK_GL_API void glTexEnvfv(GLenum target, GLenum pname, const GLfloat* params) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_ENV || pname != GL_TEXTURE_ENV_COLOR) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set4(s, s.unit[s.active_unit].env.color, params, kDirtyTexEnv);
}

ORIONVK_GL_API void glTexGeni(GLenum coord, GLenum pname, GLint param) {
    State& s = ORIONVK_GL_CTX();
    if (coord - GL_S > GL_Q - GL_S || pname != GL_TEXTURE_GEN_MODE || GLenum(param) != GL_EYE_LINEAR)
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set(s, s.unit[s.active_unit].gen_mode[coord - GL_S], GLenum(param), kDirtyTexGen);
}

ORIONVK_GL_API void glTexGenfv(GLenum coord, GLenum pname, const GLfloat* params) {
    State& s = ORIONVK_GL_CTX();
    // 1.12.2 also passes OBJECT_LINEAR (0x2401) as pname (bus.a(Lbus$u;ILjava/nio/FloatBuffer;)):
    // not a TexGen pname, so INVALID_ENUM exactly as on a desktop driver.
    if (coord - GL_S > GL_Q - GL_S || pname != GL_EYE_PLANE) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    // 2.12.4: (p1 p2 p3 p4) M^-1, M = modelview when specified.
    Mat4 inv;
    if (!mat_inverse(inv, modelview_top(s))) std::memset(&inv, 0, sizeof inv);
    float plane[4];
    for (int j = 0; j < 4; ++j)
        plane[j] = params[0] * inv.m[j * 4 + 0] + params[1] * inv.m[j * 4 + 1] + params[2] * inv.m[j * 4 + 2] +
                   params[3] * inv.m[j * 4 + 3];
    set4(s, s.unit[s.active_unit].eye_plane[coord - GL_S], plane, kDirtyTexGen);
}

// ---- framebuffer clear values, viewport, pixel store --------------------------------------------
ORIONVK_GL_API void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    State& s = ORIONVK_GL_CTX();
    set4(s, s.clear_color, clamp01(r), clamp01(g), clamp01(b), clamp01(a), kDirtyClear);  // clampf
}

ORIONVK_GL_API void glClearDepth(GLdouble depth) {
    State& s = ORIONVK_GL_CTX();
    set(s, s.clear_depth, depth < 0.0 ? 0.0 : depth > 1.0 ? 1.0 : depth, kDirtyClear);  // clampd
}

ORIONVK_GL_API void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    State& s = ORIONVK_GL_CTX();
    GLint* v = s.viewport;
    if (v[0] != x || v[1] != y || v[2] != width || v[3] != height) {
        v[0] = x;
        v[1] = y;
        v[2] = width;
        v[3] = height;
        s.dirty |= kDirtyViewport;
    }
    s.viewport_set = true;
}

ORIONVK_GL_API void glPixelStorei(GLenum pname, GLint param) {
    State& s = ORIONVK_GL_CTX();
    switch (pname) {
        case GL_UNPACK_ALIGNMENT: s.unpack_alignment = param; return;
        case GL_PACK_ALIGNMENT: s.pack_alignment = param; return;
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}

// ---- current attributes (outside glBegin/glEnd; S5 adds the inside case) ------------------------
ORIONVK_GL_API void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    State& s = ORIONVK_GL_CTX();
    set4(s, s.color, r, g, b, a, kDirtyCurrent);
    track_color(s);
}

ORIONVK_GL_API void glNormal3f(GLfloat x, GLfloat y, GLfloat z) {
    State& s = ORIONVK_GL_CTX();
    if (s.normal[0] != x || s.normal[1] != y || s.normal[2] != z) {
        s.normal[0] = x;
        s.normal[1] = y;
        s.normal[2] = z;
        s.dirty |= kDirtyCurrent;
    }
}

ORIONVK_GL_API void glTexCoord2f(GLfloat u, GLfloat v) {
    State& s = ORIONVK_GL_CTX();
    set4(s, s.unit[0].texcoord, u, v, 0.f, 1.f, kDirtyCurrent);
}

ORIONVK_GL_API void glMultiTexCoord2f(GLenum target, GLfloat u, GLfloat v) {
    State& s = ORIONVK_GL_CTX();
    std::uint8_t unit;
    if (!unit_index(target, unit)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set4(s, s.unit[unit].texcoord, u, v, 0.f, 1.f, kDirtyCurrent);
}

// ---- attribute stack (D44) ----------------------------------------------------------------------
namespace {

// Enables in the lighting group (glspec30 6.2: attribute "lighting/enable").
constexpr std::uint32_t kLightingEnables =
    (1u << kCapLighting) | (1u << kCapColorMaterial) | (((1u << kLights) - 1) << kCapLight0);

}  // namespace

ORIONVK_GL_API void glPushAttrib(GLbitfield mask) {
    State& s = ORIONVK_GL_CTX();
    if (s.attrib_depth == kAttribDepth) return ORIONVK_GL_ERROR(s, GL_STACK_OVERFLOW);
#if ORIONVK_VK_DEBUG
    static bool warned;
    if ((mask & ~(GL_ENABLE_BIT | GL_LIGHTING_BIT)) && !warned) {
        warned = true;
        ORIONVK_LOGW("glPushAttrib(0x%X): only ENABLE_BIT and LIGHTING_BIT are saved (D44)", mask);
    }
#endif
    AttribRecord& a = s.attrib[s.attrib_depth++];
    a.mask = mask;
    a.enables = s.enables;
    for (int u = 0; u < kUnits; ++u) a.unit_enables[u] = s.unit[u].enables;
    if (mask & GL_LIGHTING_BIT) {
        a.lighting = s.lighting;
        a.shade_model = s.raster.shade_model;
    }
}

ORIONVK_GL_API void glPopAttrib() {
    State& s = ORIONVK_GL_CTX();
    if (s.attrib_depth == 0) return ORIONVK_GL_ERROR(s, GL_STACK_UNDERFLOW);
    const AttribRecord& a = s.attrib[--s.attrib_depth];
    std::uint32_t restore = 0;
    if (a.mask & GL_ENABLE_BIT) {
        restore = ~0u;
        for (int u = 0; u < kUnits; ++u) set(s, s.unit[u].enables, a.unit_enables[u], kDirtyEnable);
    }
    if (a.mask & GL_LIGHTING_BIT) {
        restore |= kLightingEnables;
        if (std::memcmp(&s.lighting, &a.lighting, sizeof a.lighting) != 0) {
            s.lighting = a.lighting;
            s.dirty |= kDirtyLighting;
        }
        set(s, s.raster.shade_model, a.shade_model, kDirtyShade);
    }
    set(s, s.enables, (s.enables & ~restore) | (a.enables & restore), kDirtyEnable);
}
