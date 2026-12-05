// State queries (S4). pnames = what 1.12.2 and LWJGL's GL.createCapabilities pass
// (docs/gl_args_1.12.2.txt); answers per D11 (GL 3.0, no extensions), D14, D41, D49.
#include "gl/entry.hpp"

using namespace orionvk::gl;

ORIONVK_GL_API GLenum glGetError() {
    State& s = ORIONVK_GL_CTX();
    const GLenum e = s.error;
    s.error = GL_NO_ERROR;
    return e;
}

ORIONVK_GL_API const GLubyte* glGetString(GLenum name) {
    State& s = ORIONVK_GL_CTX();
    const char* r;
    switch (name) {
        case GL_VENDOR: r = "OrionVK"; break;      // D14
        case GL_RENDERER: r = device.renderer; break;
        case GL_VERSION: r = "3.0"; break;
        case GL_EXTENSIONS: r = ""; break;         // D11: none (LWJGL reads it only below 3.0)
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM); return nullptr;
    }
    return reinterpret_cast<const GLubyte*>(r);
}

ORIONVK_GL_API const GLubyte* glGetStringi(GLenum name, GLuint index) {
    State& s = ORIONVK_GL_CTX();
    // NUM_EXTENSIONS is 0, so every index is out of range (LWJGL's loop runs zero times).
    (void)index;
    ORIONVK_GL_ERROR(s, name == GL_EXTENSIONS ? GL_INVALID_VALUE : GL_INVALID_ENUM);
    return nullptr;
}

ORIONVK_GL_API void glGetIntegerv(GLenum pname, GLint* data) {
    State& s = ORIONVK_GL_CTX();
    switch (pname) {
        case GL_MAJOR_VERSION: *data = 3; return;
        case GL_MINOR_VERSION: *data = 0; return;
        case GL_NUM_EXTENSIONS: *data = 0; return;
        case GL_CONTEXT_FLAGS: *data = 0; return;  // not forward-compatible (D14)
        case GL_VIEWPORT:
            for (int i = 0; i < 4; ++i) data[i] = s.viewport[i];
            return;
        case GL_MAX_TEXTURE_IMAGE_UNITS:
        case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: *data = kUnits; return;  // D41
        case GL_MAX_VERTEX_ATTRIBS: *data = device.max_vertex_attribs; return;  // D49
        case GL_MAX_ARRAY_TEXTURE_LAYERS: *data = device.max_array_texture_layers; return;
        case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS:
        case GL_MAX_VERTEX_UNIFORM_COMPONENTS: *data = device.max_uniform_components; return;
        // CONTEXT_PROFILE_MASK (0x9126) is GL 3.2: LWJGL asks only for >= 3.2, and 3.0 rejects it.
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}

ORIONVK_GL_API void glGetFloatv(GLenum pname, GLfloat* data) {
    State& s = ORIONVK_GL_CTX();
    switch (pname) {
        case GL_MODELVIEW_MATRIX: std::memcpy(data, s.modelview[s.modelview_depth].m, sizeof(Mat4)); return;
        case GL_PROJECTION_MATRIX: std::memcpy(data, s.projection[s.projection_depth].m, sizeof(Mat4)); return;
        default: ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
}
