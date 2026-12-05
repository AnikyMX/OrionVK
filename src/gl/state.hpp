#pragma once
// GL state decomposition (S4). One State per EGL context, split into small blocks; each setter
// compares, writes on change and sets the block's dirty bit (D46). S6 turns dirty blocks into pipeline
// keys / push constants. Only state 1.12.2 can change is stored (docs/gl_args_1.12.2.txt); state no
// exported entry point can change stays at its GL 3.0 initial value (glspec30, chapter 6 tables)
// and is a constant in kFixed below.
#include <cstdint>

#include "gl/enums.hpp"

namespace orionvk::gl {

constexpr int kUnits = 4;          // D41
constexpr int kLights = 8;         // GL_LIGHT0..7 (bus$q$1 loops i < 8)
constexpr int kMatrixDepth = 32;   // D43: every matrix stack
constexpr int kAttribDepth = 16;   // D44

// Column-major 4x4 (glspec30 2.12.2).
struct Mat4 {
    float m[16];
};

// Dirty bits, one per block (D46).
enum Dirty : std::uint32_t {
    kDirtyEnable = 1u << 0,      // State::enables / Unit::enables
    kDirtyBlend = 1u << 1,       // Raster::blend_*
    kDirtyDepth = 1u << 2,       // Raster::depth_*
    kDirtyRaster = 1u << 3,      // cull, polygon mode/offset, line width, color mask, logic op
    kDirtyAlpha = 1u << 4,       // alpha func / ref
    kDirtyShade = 1u << 5,       // shade model
    kDirtyFog = 1u << 6,
    kDirtyLighting = 1u << 7,    // lights, light model, material, color material
    kDirtyTexEnv = 1u << 8,
    kDirtyTexGen = 1u << 9,
    kDirtyModelview = 1u << 10,
    kDirtyProjection = 1u << 11,
    kDirtyTexMatrix = 1u << 12,
    kDirtyViewport = 1u << 13,
    kDirtyClear = 1u << 14,      // clear color / depth
    kDirtyCurrent = 1u << 15,    // current color / normal / texcoords
    kDirtyClient = 1u << 16,     // client array enables
    kDirtyTexture = 1u << 17,    // texture bindings (S7; texture object changes go through texture_generation)
    kDirtyTarget = 1u << 18,     // framebuffer binding (S7)
};

// Global enables: bit = Cap index.
enum Cap : std::uint8_t {
    kCapCullFace, kCapLighting, kCapColorMaterial, kCapFog, kCapDepthTest, kCapNormalize,
    kCapAlphaTest, kCapBlend, kCapColorLogicOp, kCapPolygonOffsetLine, kCapPolygonOffsetFill,
    kCapRescaleNormal, kCapLight0,  // kCapLight0 + i, i < kLights
    kCapCount = kCapLight0 + kLights,
};
static_assert(kCapCount <= 32);

// Per-unit enables (Unit::enables): TEXTURE_2D, TEXTURE_GEN_S/T/R/Q.
enum UnitCap : std::uint8_t { kUnitTexture2D = 1u << 0, kUnitGenS = 1u << 1 };  // GEN_S << coord

// Client array enables (State::client): vertex, normal, color, texcoord << unit.
enum ClientBit : std::uint8_t { kClientVertex = 1u << 0, kClientNormal = 1u << 1, kClientColor = 1u << 2,
                                kClientTexCoord0 = 1u << 3 };  // << unit
static_assert(3 + kUnits <= 8);

// Vertex arrays (S5), indexed like ClientBit: vertex, normal, color, texcoord0 + unit.
enum ArrayIndex : std::uint8_t { kArrayVertex, kArrayNormal, kArrayColor, kArrayTexCoord0,
                                 kArrayCount = kArrayTexCoord0 + kUnits };

struct ArrayPointer {
    std::uintptr_t pointer;  // client address, or offset into `buffer`
    GLuint buffer;           // ARRAY_BUFFER binding when the pointer was set (0 = client memory)
    GLenum type;
    GLint size;              // values per vertex (normal: always 3)
    GLsizei stride;          // as given (0 = tightly packed)
};

struct Raster {
    GLenum cull_mode;          // FRONT / BACK / FRONT_AND_BACK
    GLenum polygon_mode[2];    // front, back (only FILL is reachable)
    float offset_factor, offset_units;
    float line_width;
    std::uint8_t color_mask;   // bit 0..3 = R G B A
    GLenum logic_op;
    GLenum blend_src_rgb, blend_dst_rgb, blend_src_alpha, blend_dst_alpha;
    GLenum blend_equation;     // RGB and alpha (no BlendEquationSeparate entry point)
    GLenum depth_func;
    bool depth_mask;
    GLenum alpha_func;
    float alpha_ref;
    GLenum shade_model;
};

struct Fog {
    GLenum mode;
    float density, start, end;
    float color[4];
};

struct Light {
    float ambient[4], diffuse[4], specular[4];
    float position[4];  // eye coordinates (transformed by the modelview at glLightfv time)
};

struct Lighting {
    Light light[kLights];
    float model_ambient[4];
    GLenum cm_face, cm_mode;          // glColorMaterial
    float mat_ambient[2][4];          // [front, back]; tracked from the current color (2.19.3)
    float mat_diffuse[2][4];
};

struct TexEnv {
    GLenum mode;
    GLenum combine_rgb, combine_alpha;
    GLenum src_rgb[3], src_alpha[3];
    GLenum op_rgb[3], op_alpha[3];
    float rgb_scale, alpha_scale;
    float color[4];
};

struct Unit {
    std::uint8_t enables;     // UnitCap bits
    TexEnv env;
    GLenum gen_mode[4];       // S T R Q (only EYE_LINEAR is reachable)
    float eye_plane[4][4];    // p * M^-1 at glTexGenfv time (2.12.4)
    Mat4 tex_stack[kMatrixDepth];
    int tex_depth;            // index of the top
    float texcoord[4];        // current texture coordinates
    GLuint texture;           // TEXTURE_2D binding (S7)
};

// glPushAttrib(ENABLE_BIT | LIGHTING_BIT) record (D44).
struct AttribRecord {
    GLbitfield mask;
    std::uint32_t enables;
    std::uint8_t unit_enables[kUnits];
    Lighting lighting;
    GLenum shade_model;
};

struct State {
    std::uint32_t dirty;      // Dirty bits; S6 clears what it consumed
    GLenum error;             // sticky first error (D42)

    std::uint32_t enables;    // Cap bits
    std::uint8_t client;      // ClientBit bits
    std::uint8_t active_unit;         // glActiveTexture - GL_TEXTURE0
    std::uint8_t client_active_unit;  // glClientActiveTexture - GL_TEXTURE0
    GLenum matrix_mode;

    Raster raster;
    Fog fog;
    Lighting lighting;
    Unit unit[kUnits];

    Mat4 modelview[kMatrixDepth];
    int modelview_depth;
    Mat4 projection[kMatrixDepth];
    int projection_depth;

    GLint viewport[4];        // x, y, w, h (logical, pre-rotation)
    bool viewport_set;        // initialized from the surface at first make-current (2.12.1)
    float clear_color[4];
    double clear_depth;
    GLint unpack_alignment, pack_alignment;

    float color[4];           // current color
    float normal[3];          // current normal

    AttribRecord attrib[kAttribDepth];
    int attrib_depth;         // number of pushed records

    // S5: vertex arrays, buffer binding, immediate mode, display-list compilation.
    ArrayPointer arrays[kArrayCount];
    GLuint array_buffer;      // ARRAY_BUFFER binding
    bool in_begin;            // between glBegin and glEnd
    GLenum begin_mode;
    bool compiling;           // between glNewList and glEndList (D57)

    // S7: FRAMEBUFFER (draw + read) and RENDERBUFFER bindings.
    GLuint framebuffer;
    GLuint renderbuffer;
};

// glspec30 initial values (chapter 6 tables, table 2.11, 2.12.1, 2.12.4).
void init_state(State& s);
// First make-current with a draw surface sets the viewport to its size (2.12.1).
void on_make_current(State& s, std::int32_t width, std::int32_t height);

// D45: the current context's state, set by eglMakeCurrent (D29). Not checked in Release.
extern State* cur;

// Device answers captured at eglInitialize (D14 renderer string, D49 limits).
struct DeviceInfo {
    char renderer[256];
    GLint max_vertex_attribs;
    GLint max_array_texture_layers;
    GLint max_uniform_components;
};
extern DeviceInfo device;

// D42: record the first error; Debug builds log each error code's first occurrence.
void set_error(State& s, GLenum e, const char* fn);

}  // namespace orionvk::gl
