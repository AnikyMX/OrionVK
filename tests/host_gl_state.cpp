// Host test of the GL state layer (S4, D47). CPU only.
//   host_gl_state            behaviour checks (exit 1 on the first failure)
//   host_gl_state --accepted every enum each S4 entry point accepts (tools/check_gl_accept.py)
//   host_gl_state --defaults initial state dump (tools/check_gl_defaults.py vs glspec30)
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <numbers>
#include <vector>

#include "gl/api.hpp"
#include "gl/state.hpp"

using namespace orionvk::gl;

namespace {

int g_fail = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_fail;                                                     \
        }                                                                 \
    } while (0)

State g_state;

void fresh() {
    init_state(g_state);
    cur = &g_state;
}

bool near(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps * (1.f + std::fabs(b)); }

// ---- double-precision reference matrices, written row-major from glspec30 2.12.2 -------------
struct Ref {
    double r[4][4];  // r[row][col]
};
Ref ref_identity() {
    Ref m{};
    for (int i = 0; i < 4; ++i) m.r[i][i] = 1;
    return m;
}
Ref ref_mul(const Ref& a, const Ref& b) {
    Ref c{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) c.r[i][j] += a.r[i][k] * b.r[k][j];
    return c;
}
Ref ref_rotate(double deg, double x, double y, double z) {
    const double l = std::sqrt(x * x + y * y + z * z), u[3] = {x / l, y / l, z / l};
    const double a = deg * std::numbers::pi / 180, c = std::cos(a), s = std::sin(a);
    const double S[3][3] = {{0, -u[2], u[1]}, {u[2], 0, -u[0]}, {-u[1], u[0], 0}};
    Ref m = ref_identity();
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) m.r[i][j] = u[i] * u[j] + c * ((i == j) - u[i] * u[j]) + s * S[i][j];
    return m;
}
Ref ref_translate(double x, double y, double z) {
    Ref m = ref_identity();
    m.r[0][3] = x;
    m.r[1][3] = y;
    m.r[2][3] = z;
    return m;
}
Ref ref_scale(double x, double y, double z) {
    Ref m = ref_identity();
    m.r[0][0] = x;
    m.r[1][1] = y;
    m.r[2][2] = z;
    return m;
}
Ref ref_ortho(double l, double r, double b, double t, double n, double f) {
    Ref m = ref_identity();
    m.r[0][0] = 2 / (r - l);
    m.r[1][1] = 2 / (t - b);
    m.r[2][2] = -2 / (f - n);
    m.r[0][3] = -(r + l) / (r - l);
    m.r[1][3] = -(t + b) / (t - b);
    m.r[2][3] = -(f + n) / (f - n);
    return m;
}
bool same(const Mat4& m, const Ref& r, double eps = 1e-4) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            if (std::fabs(m.m[j * 4 + i] - r.r[i][j]) > eps * (1 + std::fabs(r.r[i][j]))) return false;
    return true;
}

// ---- behaviour ----------------------------------------------------------------------------------
void test_errors_and_enables() {
    fresh();
    CHECK(glGetError() == GL_NO_ERROR);
    glEnable(GL_BLEND);
    CHECK(g_state.enables & (1u << kCapBlend));
    glEnable(0x0C11);  // SCISSOR_TEST: not in the verified set
    glEnable(0x0B90);  // STENCIL_TEST
    CHECK(glGetError() == GL_INVALID_ENUM);  // first error is sticky, one report
    CHECK(glGetError() == GL_NO_ERROR);
    for (int i = 0; i < kLights; ++i) glEnable(GL_LIGHT0 + i);
    CHECK(((g_state.enables >> kCapLight0) & 0xFF) == 0xFF);
    glEnable(GL_LIGHT0 + kLights);
    CHECK(glGetError() == GL_INVALID_ENUM);
    glDisable(GL_LIGHT0 + 3);
    CHECK(!(g_state.enables & (1u << (kCapLight0 + 3))));
    // per-unit caps follow the active unit
    glActiveTexture(GL_TEXTURE1);
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_TEXTURE_GEN_Q);
    CHECK(g_state.unit[1].enables == (kUnitTexture2D | (kUnitGenS << 3)));
    CHECK(g_state.unit[0].enables == 0);
    // glActiveTexture(0) (GlStateManager's default profile) is INVALID_ENUM and changes nothing
    glActiveTexture(0);
    CHECK(glGetError() == GL_INVALID_ENUM && g_state.active_unit == 1);
    glActiveTexture(GL_TEXTURE0 + kUnits);
    CHECK(glGetError() == GL_INVALID_ENUM && g_state.active_unit == 1);
    glActiveTexture(GL_TEXTURE0 + kUnits - 1);
    CHECK(glGetError() == GL_NO_ERROR && g_state.active_unit == kUnits - 1);
    // client state
    glClientActiveTexture(GL_TEXTURE1);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnableClientState(GL_VERTEX_ARRAY);
    CHECK(g_state.client == (kClientVertex | (kClientTexCoord0 << 1)));
    glDisableClientState(GL_VERTEX_ARRAY);
    CHECK(g_state.client == (kClientTexCoord0 << 1));
}

void test_dirty() {
    fresh();
    g_state.dirty = 0;
    glDepthFunc(GL_LESS);  // initial value: no change
    glBlendFunc(GL_ONE, GL_ZERO);
    glDisable(GL_FOG);
    CHECK(g_state.dirty == 0);
    glDepthFunc(GL_LEQUAL);
    CHECK(g_state.dirty == kDirtyDepth);
    g_state.dirty = 0;
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    CHECK(g_state.dirty == kDirtyBlend);
    g_state.dirty = 0;
    glBlendFunc(GLenum(-1), GL_ONE);  // ccv.a: unknown JSON blend factor
    CHECK(g_state.dirty == 0 && glGetError() == GL_INVALID_ENUM);
    CHECK(g_state.raster.blend_src_rgb == GL_SRC_ALPHA);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    CHECK(g_state.raster.blend_src_alpha == GL_ONE && g_state.raster.blend_dst_rgb == GL_ONE_MINUS_SRC_ALPHA);
    glAlphaFunc(GL_GREATER, 1.5f);
    CHECK(g_state.raster.alpha_ref == 1.f);  // clampf
    glClearColor(-1.f, 0.5f, 2.f, 1.f);
    CHECK(g_state.clear_color[0] == 0.f && g_state.clear_color[2] == 1.f);
    glClearDepth(3.0);
    CHECK(g_state.clear_depth == 1.0);
    glColorMask(1, 0, 1, 0);
    CHECK(g_state.raster.color_mask == 5);
    glDepthMask(0);
    CHECK(!g_state.raster.depth_mask);
}

void test_matrices() {
    fresh();
    // modelview: a sequence like 1.12.2's camera setup
    Ref r = ref_identity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glTranslatef(0.f, 0.f, -0.05f);
    r = ref_mul(r, ref_translate(0, 0, float(-0.05)));
    glRotatef(30.f, 1.f, 0.f, 0.f);
    r = ref_mul(r, ref_rotate(30, 1, 0, 0));
    glRotatef(-135.f, 0.f, 1.f, 0.f);
    r = ref_mul(r, ref_rotate(-135, 0, 1, 0));
    glRotatef(10.f, 1.f, 2.f, 3.f);
    r = ref_mul(r, ref_rotate(10, 1, 2, 3));
    glScaled(1.5, -2.0, 0.25);
    r = ref_mul(r, ref_scale(1.5, -2, 0.25));
    glTranslated(10.0, 20.0, 30.0);
    r = ref_mul(r, ref_translate(10, 20, 30));
    const float mm[16] = {1, 2, 3, 0, 0, 1, 0, 0, 0, 0, 1, 0, 4, 5, 6, 1};  // column-major
    glMultMatrixf(mm);
    Ref mr = ref_identity();
    for (int c = 0; c < 4; ++c)
        for (int rr = 0; rr < 4; ++rr) mr.r[rr][c] = mm[c * 4 + rr];
    r = ref_mul(r, mr);
    CHECK(same(g_state.modelview[g_state.modelview_depth], r));
    // projection: ortho as the GUI does (glOrtho(0, w, h, 0, 1000, 3000))
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, 854.0, 480.0, 0.0, 1000.0, 3000.0);
    CHECK(same(g_state.projection[0], ref_ortho(0, 854, 480, 0, 1000, 3000)));
    float got[16];
    glGetFloatv(GL_PROJECTION_MATRIX, got);
    CHECK(std::memcmp(got, g_state.projection[0].m, sizeof got) == 0);
    glGetFloatv(GL_MODELVIEW_MATRIX, got);
    CHECK(std::memcmp(got, g_state.modelview[0].m, sizeof got) == 0);
    // push / pop / overflow / underflow
    glMatrixMode(GL_MODELVIEW);
    const Mat4 saved = g_state.modelview[0];
    for (int i = 1; i < kMatrixDepth; ++i) glPushMatrix();
    CHECK(glGetError() == GL_NO_ERROR && g_state.modelview_depth == kMatrixDepth - 1);
    glTranslatef(1, 1, 1);
    glPushMatrix();
    CHECK(glGetError() == GL_STACK_OVERFLOW);
    for (int i = 1; i < kMatrixDepth; ++i) glPopMatrix();
    CHECK(std::memcmp(&g_state.modelview[0], &saved, sizeof saved) == 0);
    glPopMatrix();
    CHECK(glGetError() == GL_STACK_UNDERFLOW);
    // texture matrix belongs to the active unit
    glActiveTexture(GL_TEXTURE1);
    glMatrixMode(GL_TEXTURE);
    glScalef(2.f, 3.f, 4.f);
    CHECK(same(g_state.unit[1].tex_stack[0], ref_scale(2, 3, 4)));
    CHECK(same(g_state.unit[0].tex_stack[0], ref_identity()));
    glMatrixMode(0x1800);  // GL_COLOR: not reachable
    CHECK(glGetError() == GL_INVALID_ENUM && g_state.matrix_mode == GL_TEXTURE);
}

void test_lighting_texgen() {
    fresh();
    // light position is transformed by the modelview when specified
    glTranslatef(1.f, 2.f, 3.f);
    const float pos[4] = {0.f, 0.f, 1.f, 1.f};
    glLightfv(GL_LIGHT0 + 1, GL_POSITION, pos);
    const float* p = g_state.lighting.light[1].position;
    CHECK(near(p[0], 1) && near(p[1], 2) && near(p[2], 4) && near(p[3], 1));
    const float dir[4] = {0.f, 1.f, 0.f, 0.f};  // directional: w = 0, translation ignored
    glLightfv(GL_LIGHT0, GL_POSITION, dir);
    CHECK(near(g_state.lighting.light[0].position[0], 0) && near(g_state.lighting.light[0].position[1], 1));
    const float amb[4] = {0.4f, 0.4f, 0.4f, 1.f};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
    CHECK(std::memcmp(g_state.lighting.model_ambient, amb, sizeof amb) == 0);
    // color material: tracks the current color while enabled, keeps it afterwards (2.19.3)
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glColor4f(0.1f, 0.2f, 0.3f, 0.4f);
    CHECK(g_state.lighting.mat_ambient[0][0] == 0.2f);  // not enabled yet
    glEnable(GL_COLOR_MATERIAL);                         // enabling applies the current color
    CHECK(g_state.lighting.mat_ambient[0][1] == 0.2f && g_state.lighting.mat_diffuse[1][2] == 0.3f);
    glColor4f(0.5f, 0.6f, 0.7f, 0.8f);
    CHECK(g_state.lighting.mat_diffuse[0][3] == 0.8f);
    glDisable(GL_COLOR_MATERIAL);
    glColor4f(1, 1, 1, 1);
    CHECK(g_state.lighting.mat_diffuse[0][0] == 0.5f);
    // eye plane = p * M^-1 (2.12.4): with M = T(1,2,3), plane (1,0,0,0) -> (1,0,0,-1)
    const float plane[4] = {1.f, 0.f, 0.f, 0.f};
    glActiveTexture(GL_TEXTURE0 + 2);
    glTexGenfv(GL_S + 1, GL_EYE_PLANE, plane);
    const float* e = g_state.unit[2].eye_plane[1];
    CHECK(near(e[0], 1) && near(e[1], 0) && near(e[2], 0) && near(e[3], -1));
    glTexGenfv(GL_S, 0x2401, plane);  // 1.12.2 passes OBJECT_LINEAR as pname
    CHECK(glGetError() == GL_INVALID_ENUM);
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
    CHECK(glGetError() == GL_NO_ERROR);
    // texenv on the active unit
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_PRIMARY_COLOR);
    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.f);
    CHECK(g_state.unit[2].env.mode == GL_COMBINE && g_state.unit[2].env.src_rgb[1] == GL_PRIMARY_COLOR);
    CHECK(g_state.unit[2].env.rgb_scale == 2.f && g_state.unit[0].env.mode == GL_MODULATE);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_COLOR);  // alpha operands: SRC_ALPHA only
    CHECK(glGetError() == GL_INVALID_ENUM);
    // fog
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 2.f);
    glFogi(0x855A, 0x855B);  // FOG_DISTANCE_MODE_NV: extension not advertised
    CHECK(glGetError() == GL_INVALID_ENUM && g_state.fog.mode == GL_LINEAR && g_state.fog.start == 2.f);
}

void test_attrib() {
    fresh();
    glEnable(GL_LIGHTING);
    glEnable(GL_BLEND);
    glShadeModel(GL_FLAT);
    glPushAttrib(GL_ENABLE_BIT | GL_LIGHTING_BIT);  // the only mask 1.12.2 sends
    glDisable(GL_LIGHTING);
    glDisable(GL_BLEND);
    glEnable(GL_FOG);
    glActiveTexture(GL_TEXTURE1);
    glEnable(GL_TEXTURE_2D);
    const float red[4] = {1, 0, 0, 1};
    glLightfv(GL_LIGHT0, GL_DIFFUSE, red);
    glShadeModel(GL_SMOOTH);
    glDepthFunc(GL_ALWAYS);  // not in either group
    glPopAttrib();
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK((g_state.enables & (1u << kCapLighting)) && (g_state.enables & (1u << kCapBlend)));
    CHECK(!(g_state.enables & (1u << kCapFog)) && g_state.unit[1].enables == 0);
    CHECK(g_state.lighting.light[0].diffuse[1] == 1.f && g_state.raster.shade_model == GL_FLAT);
    CHECK(g_state.raster.depth_func == GL_ALWAYS);
    // LIGHTING_BIT alone restores lighting enables, not the others
    glPushAttrib(GL_LIGHTING_BIT);
    glDisable(GL_LIGHTING);
    glDisable(GL_BLEND);
    glPopAttrib();
    CHECK((g_state.enables & (1u << kCapLighting)) && !(g_state.enables & (1u << kCapBlend)));
    for (int i = 0; i < kAttribDepth; ++i) glPushAttrib(GL_ENABLE_BIT);
    CHECK(glGetError() == GL_NO_ERROR);
    glPushAttrib(GL_ENABLE_BIT);
    CHECK(glGetError() == GL_STACK_OVERFLOW);
    for (int i = 0; i < kAttribDepth; ++i) glPopAttrib();
    glPopAttrib();
    CHECK(glGetError() == GL_STACK_UNDERFLOW);
}

void test_queries() {
    fresh();
    std::strcpy(device.renderer, "Test GPU");
    device.max_vertex_attribs = 29;
    device.max_array_texture_layers = 2048;
    device.max_uniform_components = 16384;
    on_make_current(g_state, 854, 480);
    on_make_current(g_state, 100, 100);  // only the first make-current sets it
    GLint v[4] = {};
    glGetIntegerv(GL_VIEWPORT, v);
    CHECK(v[0] == 0 && v[1] == 0 && v[2] == 854 && v[3] == 480);
    glViewport(1, 2, 3, 4);
    glGetIntegerv(GL_VIEWPORT, v);
    CHECK(v[0] == 1 && v[3] == 4);
    const struct {
        GLenum pname;
        GLint want;
    } ints[] = {{GL_MAJOR_VERSION, 3}, {GL_MINOR_VERSION, 0}, {GL_NUM_EXTENSIONS, 0}, {GL_CONTEXT_FLAGS, 0},
                {GL_MAX_TEXTURE_IMAGE_UNITS, kUnits}, {GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, kUnits},
                {GL_MAX_VERTEX_ATTRIBS, 29}, {GL_MAX_ARRAY_TEXTURE_LAYERS, 2048},
                {GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, 16384}, {GL_MAX_VERTEX_UNIFORM_COMPONENTS, 16384}};
    for (const auto& q : ints) {
        GLint x = -7;
        glGetIntegerv(q.pname, &x);
        CHECK(x == q.want);
    }
    CHECK(glGetError() == GL_NO_ERROR);
    GLint x = -7;
    glGetIntegerv(0x9126, &x);  // CONTEXT_PROFILE_MASK is GL 3.2
    CHECK(x == -7 && glGetError() == GL_INVALID_ENUM);
    auto str = [](GLenum n) { return reinterpret_cast<const char*>(glGetString(n)); };
    CHECK(std::strcmp(str(GL_VENDOR), "OrionVK") == 0);
    CHECK(std::strcmp(str(GL_RENDERER), "Test GPU") == 0);
    CHECK(std::strcmp(str(GL_VERSION), "3.0") == 0);
    CHECK(std::strcmp(str(GL_EXTENSIONS), "") == 0);
    CHECK(glGetString(0x8B8C) == nullptr && glGetError() == GL_INVALID_ENUM);  // SHADING_LANGUAGE_VERSION
    CHECK(glGetStringi(GL_EXTENSIONS, 0) == nullptr && glGetError() == GL_INVALID_VALUE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    CHECK(g_state.unpack_alignment == 1 && g_state.pack_alignment == 1);
    glMultiTexCoord2f(GL_TEXTURE1, 240.f, 240.f);
    glTexCoord2f(0.5f, 0.25f);
    CHECK(g_state.unit[1].texcoord[0] == 240.f && g_state.unit[1].texcoord[3] == 1.f);
    CHECK(g_state.unit[0].texcoord[1] == 0.25f);
}

// ---- --accepted: every value in [-1, 0xFFFF] each enum parameter accepts ------------------------
using Fn = void (*)(GLenum);
void sweep(const char* name, int arg, Fn call) {
    std::printf("%s arg%d:", name, arg);
    for (long v = -1; v <= 0xFFFF; ++v) {
        fresh();
        call(GLenum(v));
        if (glGetError() == GL_NO_ERROR) std::printf(" %ld", v);
    }
    std::printf("\n");
}
// Accepted if any of `firsts` makes the call succeed (second argument depends on the first).
void sweep2(const char* name, int arg, std::initializer_list<GLenum> firsts, void (*call)(GLenum, GLenum)) {
    std::printf("%s arg%d:", name, arg);
    for (long v = -1; v <= 0xFFFF; ++v) {
        for (GLenum f : firsts) {
            fresh();
            call(f, GLenum(v));
            if (glGetError() == GL_NO_ERROR) {
                std::printf(" %ld", v);
                break;
            }
        }
    }
    std::printf("\n");
}

void dump_accepted() {
    static GLint ibuf[16];
    static GLfloat fbuf[16];
    static const GLfloat four[4] = {0, 0, 0, 1};
    sweep("glEnable", 0, [](GLenum v) { glEnable(v); });
    sweep("glDisable", 0, [](GLenum v) { glDisable(v); });
    sweep("glEnableClientState", 0, [](GLenum v) { glEnableClientState(v); });
    sweep("glDisableClientState", 0, [](GLenum v) { glDisableClientState(v); });
    sweep("glActiveTexture", 0, [](GLenum v) { glActiveTexture(v); });
    sweep("glClientActiveTexture", 0, [](GLenum v) { glClientActiveTexture(v); });
    sweep("glMultiTexCoord2f", 0, [](GLenum v) { glMultiTexCoord2f(v, 0, 0); });
    sweep("glAlphaFunc", 0, [](GLenum v) { glAlphaFunc(v, 0.5f); });
    sweep("glBlendFunc", 0, [](GLenum v) { glBlendFunc(v, GL_ZERO); });
    sweep("glBlendFunc", 1, [](GLenum v) { glBlendFunc(GL_ONE, v); });
    sweep("glBlendFuncSeparate", 0, [](GLenum v) { glBlendFuncSeparate(v, GL_ZERO, GL_ONE, GL_ZERO); });
    sweep("glBlendFuncSeparate", 1, [](GLenum v) { glBlendFuncSeparate(GL_ONE, v, GL_ONE, GL_ZERO); });
    sweep("glBlendFuncSeparate", 2, [](GLenum v) { glBlendFuncSeparate(GL_ONE, GL_ZERO, v, GL_ZERO); });
    sweep("glBlendFuncSeparate", 3, [](GLenum v) { glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, v); });
    sweep("glBlendEquation", 0, [](GLenum v) { glBlendEquation(v); });
    sweep("glDepthFunc", 0, [](GLenum v) { glDepthFunc(v); });
    sweep("glLogicOp", 0, [](GLenum v) { glLogicOp(v); });
    sweep("glCullFace", 0, [](GLenum v) { glCullFace(v); });
    sweep("glPolygonMode", 0, [](GLenum v) { glPolygonMode(v, GL_FILL); });
    sweep("glPolygonMode", 1, [](GLenum v) { glPolygonMode(GL_FRONT, v); });
    sweep("glShadeModel", 0, [](GLenum v) { glShadeModel(v); });
    sweep("glFogf", 0, [](GLenum v) { glFogf(v, 1.f); });
    sweep("glFogi", 0, [](GLenum v) { glFogi(v, GLint(GL_EXP)); });
    sweep("glFogi", 1, [](GLenum v) { glFogi(GL_FOG_MODE, GLint(v)); });
    sweep("glFogfv", 0, [](GLenum v) { glFogfv(v, four); });
    sweep("glLightfv", 0, [](GLenum v) { glLightfv(v, GL_AMBIENT, four); });
    sweep("glLightfv", 1, [](GLenum v) { glLightfv(GL_LIGHT0, v, four); });
    sweep("glLightModelfv", 0, [](GLenum v) { glLightModelfv(v, four); });
    sweep("glColorMaterial", 0, [](GLenum v) { glColorMaterial(v, GL_AMBIENT); });
    sweep("glColorMaterial", 1, [](GLenum v) { glColorMaterial(GL_FRONT, v); });
    sweep("glTexEnvf", 0, [](GLenum v) { glTexEnvf(v, GL_RGB_SCALE, 1.f); });
    sweep("glTexEnvf", 1, [](GLenum v) { glTexEnvf(GL_TEXTURE_ENV, v, 1.f); });
    sweep("glTexEnvfv", 0, [](GLenum v) { glTexEnvfv(v, GL_TEXTURE_ENV_COLOR, four); });
    sweep("glTexEnvfv", 1, [](GLenum v) { glTexEnvfv(GL_TEXTURE_ENV, v, four); });
    sweep("glTexEnvi", 0, [](GLenum v) { glTexEnvi(v, GL_TEXTURE_ENV_MODE, GLint(GL_MODULATE)); });
    // pname accepted with at least one value; values accepted for at least one pname
    sweep2("glTexEnvi", 1, {GL_MODULATE, GL_SRC_COLOR, GL_SRC_ALPHA, GL_TEXTURE},
           [](GLenum f, GLenum v) { glTexEnvi(GL_TEXTURE_ENV, v, GLint(f)); });
    sweep2("glTexEnvi", 2,
           {GL_TEXTURE_ENV_MODE, GL_COMBINE_RGB, GL_COMBINE_ALPHA, GL_SRC0_RGB, GL_SRC0_ALPHA, GL_OPERAND0_RGB,
            GL_OPERAND0_ALPHA},
           [](GLenum f, GLenum v) { glTexEnvi(GL_TEXTURE_ENV, f, GLint(v)); });
    sweep("glTexGeni", 0, [](GLenum v) { glTexGeni(v, GL_TEXTURE_GEN_MODE, GLint(GL_EYE_LINEAR)); });
    sweep("glTexGeni", 1, [](GLenum v) { glTexGeni(GL_S, v, GLint(GL_EYE_LINEAR)); });
    sweep("glTexGeni", 2, [](GLenum v) { glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GLint(v)); });
    sweep("glTexGenfv", 0, [](GLenum v) { glTexGenfv(v, GL_EYE_PLANE, four); });
    sweep("glTexGenfv", 1, [](GLenum v) { glTexGenfv(GL_S, v, four); });
    sweep("glPixelStorei", 0, [](GLenum v) { glPixelStorei(v, 1); });
    sweep("glMatrixMode", 0, [](GLenum v) { glMatrixMode(v); });
    sweep("glGetString", 0, [](GLenum v) { (void)glGetString(v); });
    sweep("glGetStringi", 0, [](GLenum v) { (void)glGetStringi(v, 0); });
    sweep("glGetIntegerv", 0, [](GLenum v) { glGetIntegerv(v, ibuf); });
    sweep("glGetFloatv", 0, [](GLenum v) { glGetFloatv(v, fbuf); });
}

// ---- --defaults: initial state, named after the glspec30 state tables ---------------------------
const char* en(GLenum v) {
    switch (v) {
        case GL_ZERO: return "ZERO";
        case GL_ONE: return "ONE";
        case GL_SRC_COLOR: return "SRC_COLOR";
        case GL_SRC_ALPHA: return "SRC_ALPHA";
        case GL_LESS: return "LESS";
        case GL_ALWAYS: return "ALWAYS";
        case GL_BACK: return "BACK";
        case GL_FRONT_AND_BACK: return "FRONT_AND_BACK";
        case GL_FILL: return "FILL";
        case GL_SMOOTH: return "SMOOTH";
        case GL_COPY: return "COPY";
        case GL_FUNC_ADD: return "FUNC_ADD";
        case GL_EXP: return "EXP";
        case GL_AMBIENT_AND_DIFFUSE: return "AMBIENT_AND_DIFFUSE";
        case GL_MODULATE: return "MODULATE";
        case GL_TEXTURE: return "TEXTURE";
        case GL_PREVIOUS: return "PREVIOUS";
        case GL_CONSTANT: return "CONSTANT";
        case GL_EYE_LINEAR: return "EYE_LINEAR";
        case GL_FLOAT: return "FLOAT";
        case GL_MODELVIEW: return "MODELVIEW";
        default: return "?";
    }
}
void pf(const char* k, const float* v, int n) {
    std::printf("%s =", k);
    for (int i = 0; i < n; ++i) std::printf(" %g", double(v[i]));
    std::printf("\n");
}
void pb(const char* k, bool b) { std::printf("%s = %s\n", k, b ? "TRUE" : "FALSE"); }
void pe(const char* k, GLenum e) { std::printf("%s = %s\n", k, en(e)); }

void dump_defaults() {
    fresh();
    const State& s = g_state;
    const Raster& r = s.raster;
    pf("CURRENT COLOR", s.color, 4);
    pf("CURRENT TEXTURE COORDS", s.unit[0].texcoord, 4);
    pf("CURRENT NORMAL", s.normal, 3);
    for (int u = 0; u < kUnits; ++u) {  // every unit must hold the same initial values
        if (std::memcmp(&s.unit[u], &s.unit[0], sizeof(Unit)) != 0) std::printf("UNIT %d DIFFERS\n", u);
    }
    pb("VERTEX ARRAY", s.client & kClientVertex);
    pb("NORMAL ARRAY", s.client & kClientNormal);
    pb("COLOR ARRAY", s.client & kClientColor);
    pb("TEXTURE COORD ARRAY", s.client & kClientTexCoord0);
    // S5 vertex arrays (texcoord arrays: every unit like unit 0)
    const char* an[kArrayCount] = {"VERTEX ARRAY", "NORMAL ARRAY", "COLOR ARRAY", "TEXTURE COORD ARRAY"};
    for (int i = 0; i < 4; ++i) {
        char k[64];
        const ArrayPointer& a = s.arrays[i];
        if (i != kArrayNormal) {
            std::snprintf(k, sizeof k, "%s SIZE", an[i]);
            std::printf("%s = %d\n", k, a.size);
        }
        std::snprintf(k, sizeof k, "%s TYPE", an[i]);
        pe(k, a.type);
        std::snprintf(k, sizeof k, "%s STRIDE", an[i]);
        std::printf("%s = %d\n", k, a.stride);
        std::snprintf(k, sizeof k, "%s POINTER", an[i]);
        std::printf("%s = %d\n", k, int(a.pointer));
        std::snprintf(k, sizeof k, "%s BUFFER BINDING", an[i]);
        std::printf("%s = %u\n", k, a.buffer);
    }
    for (int u = 1; u < kUnits; ++u)
        if (std::memcmp(&s.arrays[kArrayTexCoord0 + u], &s.arrays[kArrayTexCoord0], sizeof(ArrayPointer)) != 0)
            std::printf("TEXCOORD ARRAY %d DIFFERS\n", u);
    std::printf("ARRAY BUFFER BINDING = %u\n", s.array_buffer);
    pe("MATRIX MODE", s.matrix_mode);
    pf("MODELVIEW MATRIX", s.modelview[0].m, 16);
    pf("PROJECTION MATRIX", s.projection[0].m, 16);
    pf("TEXTURE MATRIX", s.unit[0].tex_stack[0].m, 16);
    std::printf("MODELVIEW STACK DEPTH = %d\n", s.modelview_depth + 1);
    std::printf("PROJECTION STACK DEPTH = %d\n", s.projection_depth + 1);
    std::printf("TEXTURE STACK DEPTH = %d\n", s.unit[0].tex_depth + 1);
    std::printf("ATTRIB STACK DEPTH = %d\n", s.attrib_depth);
    pb("NORMALIZE", s.enables & (1u << kCapNormalize));
    pb("RESCALE NORMAL", s.enables & (1u << kCapRescaleNormal));
    pf("FOG COLOR", s.fog.color, 4);
    pf("FOG DENSITY", &s.fog.density, 1);
    pf("FOG START", &s.fog.start, 1);
    pf("FOG END", &s.fog.end, 1);
    pe("FOG MODE", s.fog.mode);
    pb("FOG", s.enables & (1u << kCapFog));
    pe("SHADE MODEL", r.shade_model);
    pb("LIGHTING", s.enables & (1u << kCapLighting));
    pb("COLOR MATERIAL", s.enables & (1u << kCapColorMaterial));
    pe("COLOR MATERIAL PARAMETER", s.lighting.cm_mode);
    pe("COLOR MATERIAL FACE", s.lighting.cm_face);
    pf("MATERIAL AMBIENT FRONT", s.lighting.mat_ambient[0], 4);
    pf("MATERIAL AMBIENT BACK", s.lighting.mat_ambient[1], 4);
    pf("MATERIAL DIFFUSE FRONT", s.lighting.mat_diffuse[0], 4);
    pf("MATERIAL DIFFUSE BACK", s.lighting.mat_diffuse[1], 4);
    pf("LIGHT MODEL AMBIENT", s.lighting.model_ambient, 4);
    for (int i = 0; i < kLights; ++i) {
        char k[64];
        std::snprintf(k, sizeof k, "LIGHT%d AMBIENT", i);
        pf(k, s.lighting.light[i].ambient, 4);
        std::snprintf(k, sizeof k, "LIGHT%d DIFFUSE", i);
        pf(k, s.lighting.light[i].diffuse, 4);
        std::snprintf(k, sizeof k, "LIGHT%d SPECULAR", i);
        pf(k, s.lighting.light[i].specular, 4);
        std::snprintf(k, sizeof k, "LIGHT%d POSITION", i);
        pf(k, s.lighting.light[i].position, 4);
        std::snprintf(k, sizeof k, "LIGHT%d", i);
        pb(k, s.enables & (1u << (kCapLight0 + i)));
    }
    pf("LINE WIDTH", &r.line_width, 1);
    pb("CULL FACE", s.enables & (1u << kCapCullFace));
    pe("CULL FACE MODE", r.cull_mode);
    pe("POLYGON MODE FRONT", r.polygon_mode[0]);
    pe("POLYGON MODE BACK", r.polygon_mode[1]);
    pf("POLYGON OFFSET FACTOR", &r.offset_factor, 1);
    pf("POLYGON OFFSET UNITS", &r.offset_units, 1);
    pb("POLYGON OFFSET LINE", s.enables & (1u << kCapPolygonOffsetLine));
    pb("POLYGON OFFSET FILL", s.enables & (1u << kCapPolygonOffsetFill));
    std::printf("ACTIVE TEXTURE = TEXTURE%d\n", s.active_unit);
    std::printf("CLIENT ACTIVE TEXTURE = TEXTURE%d\n", s.client_active_unit);
    pb("TEXTURE 2D", s.unit[0].enables & kUnitTexture2D);
    const TexEnv& e = s.unit[0].env;
    pe("TEXTURE ENV MODE", e.mode);
    pf("TEXTURE ENV COLOR", e.color, 4);
    for (int c = 0; c < 4; ++c) {
        char k[64];
        std::snprintf(k, sizeof k, "TEXTURE GEN %c", "STRQ"[c]);
        pb(k, s.unit[0].enables & (kUnitGenS << c));
        std::snprintf(k, sizeof k, "EYE PLANE %c", "STRQ"[c]);
        pf(k, s.unit[0].eye_plane[c], 4);
        std::snprintf(k, sizeof k, "TEXTURE GEN MODE %c", "STRQ"[c]);
        pe(k, s.unit[0].gen_mode[c]);
    }
    pe("COMBINE RGB", e.combine_rgb);
    pe("COMBINE ALPHA", e.combine_alpha);
    for (int i = 0; i < 3; ++i) {
        char k[64];
        std::snprintf(k, sizeof k, "SRC%d RGB", i);
        pe(k, e.src_rgb[i]);
        std::snprintf(k, sizeof k, "SRC%d ALPHA", i);
        pe(k, e.src_alpha[i]);
        std::snprintf(k, sizeof k, "OPERAND%d RGB", i);
        pe(k, e.op_rgb[i]);
        std::snprintf(k, sizeof k, "OPERAND%d ALPHA", i);
        pe(k, e.op_alpha[i]);
    }
    pf("RGB SCALE", &e.rgb_scale, 1);
    pf("ALPHA SCALE", &e.alpha_scale, 1);
    pb("ALPHA TEST", s.enables & (1u << kCapAlphaTest));
    pe("ALPHA TEST FUNC", r.alpha_func);
    pf("ALPHA TEST REF", &r.alpha_ref, 1);
    pb("DEPTH TEST", s.enables & (1u << kCapDepthTest));
    pe("DEPTH FUNC", r.depth_func);
    pb("BLEND", s.enables & (1u << kCapBlend));
    pe("BLEND SRC RGB", r.blend_src_rgb);
    pe("BLEND SRC ALPHA", r.blend_src_alpha);
    pe("BLEND DST RGB", r.blend_dst_rgb);
    pe("BLEND DST ALPHA", r.blend_dst_alpha);
    pe("BLEND EQUATION RGB", r.blend_equation);
    pe("BLEND EQUATION ALPHA", r.blend_equation);
    pb("COLOR LOGIC OP", s.enables & (1u << kCapColorLogicOp));
    pe("LOGIC OP MODE", r.logic_op);
    std::printf("COLOR WRITEMASK = %s\n", r.color_mask == 0xF ? "(TRUE,TRUE,TRUE,TRUE)" : "?");
    pb("DEPTH WRITEMASK", r.depth_mask);
    pf("COLOR CLEAR VALUE", s.clear_color, 4);
    std::printf("DEPTH CLEAR VALUE = %g\n", s.clear_depth);
    std::printf("UNPACK ALIGNMENT = %d\n", s.unpack_alignment);
    std::printf("PACK ALIGNMENT = %d\n", s.pack_alignment);
    std::printf("VIEWPORT = %d %d %d %d\n", s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--accepted") == 0) {
        dump_accepted();
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--defaults") == 0) {
        dump_defaults();
        return 0;
    }
    test_errors_and_enables();
    test_dirty();
    test_matrices();
    test_lighting_texgen();
    test_attrib();
    test_queries();
    if (g_fail) {
        std::fprintf(stderr, "host_gl_state: %d check(s) failed\n", g_fail);
        return 1;
    }
    std::printf("host_gl_state: all checks passed\n");
    return 0;
}
