// Matrix stacks (S4, D43: float, depth 32 each). Formulas: glspec30 2.12.2 (column-major,
// C' = C * M; Rotate R = uu^T + cos(a)(I - uu^T) + sin(a)S; Translate; Scale; Ortho).
#include <cmath>
#include <numbers>

#include "gl/entry.hpp"
#include "gl/geometry.hpp"

namespace orionvk::gl {

void mat_identity(Mat4& m) {
    std::memset(&m, 0, sizeof m);
    m.m[0] = m.m[5] = m.m[10] = m.m[15] = 1.f;
}

void mat_mul(Mat4& c, const Mat4& a, const Mat4& b) { mat_mul(c.m, a.m, b.m); }

// Row by row: row i of the product needs only row i of a, so c may alias a with no temporary
// (b must not alias c). Scalars only: no stack array, no stack-protector canary.
void mat_mul(float* c, const float* a, const float* b) {
    for (int row = 0; row < 4; ++row) {
        const float a0 = a[row], a1 = a[4 + row], a2 = a[8 + row], a3 = a[12 + row];
        for (int col = 0; col < 4; ++col)
            c[col * 4 + row] = a0 * b[col * 4] + a1 * b[col * 4 + 1] + a2 * b[col * 4 + 2] + a3 * b[col * 4 + 3];
    }
}

void mat_xform(float out[4], const Mat4& m, const float v[4]) {
    float r[4];
    for (int row = 0; row < 4; ++row)
        r[row] = m.m[row] * v[0] + m.m[4 + row] * v[1] + m.m[8 + row] * v[2] + m.m[12 + row] * v[3];
    std::memcpy(out, r, sizeof r);
}

// Gauss-Jordan with partial pivoting (slow path: glTexGenfv only).
bool mat_inverse(Mat4& out, const Mat4& in) {
    float a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            a[r][c] = in.m[c * 4 + r];
            a[r][c + 4] = r == c ? 1.f : 0.f;
        }
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (a[p][c] == 0.f) return false;
        if (p != c)
            for (int k = 0; k < 8; ++k) {
                const float t = a[c][k];
                a[c][k] = a[p][k];
                a[p][k] = t;
            }
        const float inv = 1.f / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == c || a[r][c] == 0.f) continue;
            const float f = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out.m[c * 4 + r] = a[r][c + 4];
    return true;
}

namespace {

// The matrix the current mode selects (the texture stack of the active unit for TEXTURE).
struct Top {
    Mat4* stack;
    int* depth;
    std::uint32_t bit;
};

Top top(State& s) {
    switch (s.matrix_mode) {
        case GL_PROJECTION: return {s.projection, &s.projection_depth, kDirtyProjection};
        case GL_TEXTURE: {
            Unit& u = s.unit[s.active_unit];
            return {u.tex_stack, &u.tex_depth, kDirtyTexMatrix};
        }
        default: return {s.modelview, &s.modelview_depth, kDirtyModelview};
    }
}

[[gnu::always_inline]] inline float* current(State& s) {
    const Top t = top(s);
    s.dirty |= t.bit;
    return t.stack[*t.depth].m;
}

// C * T(x,y,z): only column 3 changes (c3 += x c0 + y c1 + z c2).
void translate(State& s, float x, float y, float z) {
    float* c = current(s);
    for (int r = 0; r < 4; ++r) c[12 + r] += c[r] * x + c[4 + r] * y + c[8 + r] * z;
}

// C * S(x,y,z): columns 0..2 scale.
void scale(State& s, float x, float y, float z) {
    float* c = current(s);
    for (int r = 0; r < 4; ++r) {
        c[r] *= x;
        c[4 + r] *= y;
        c[8 + r] *= z;
    }
}

}  // namespace
}  // namespace orionvk::gl

using namespace orionvk::gl;

ORIONVK_GL_API void glMatrixMode(GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    s.matrix_mode = mode;
}

ORIONVK_GL_API void glLoadIdentity() {
    State& s = ORIONVK_GL_CTX();
    const Top t = top(s);
    mat_identity(t.stack[*t.depth]);
    s.dirty |= t.bit;
}

void orionvk::gl::matrix_mult(State& s, const GLfloat* m) {
    float* c = current(s);
    mat_mul(c, c, m);  // m is the caller's buffer or a list's copy, never one of our stacks
}

ORIONVK_GL_API void glMultMatrixf(const GLfloat* m) {
    State& s = ORIONVK_GL_CTX();
    if (s.compiling) [[unlikely]] return list_mult(s, m);  // D57
    matrix_mult(s, m);
}

ORIONVK_GL_API void glOrtho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    State& s = ORIONVK_GL_CTX();
    // D43: arguments converted to float first.
    const float fl = float(l), fr = float(r), fb = float(b), ft = float(t), fn = float(n), ff = float(f);
    const float sx = 2.f / (fr - fl), sy = 2.f / (ft - fb), sz = -2.f / (ff - fn);
    const float tx = -(fr + fl) / (fr - fl), ty = -(ft + fb) / (ft - fb), tz = -(ff + fn) / (ff - fn);
    // C * O, O = scale(sx, sy, sz) with translation column (tx, ty, tz, 1)
    float* c = current(s);
    for (int row = 0; row < 4; ++row) {
        const float c0 = c[row], c1 = c[4 + row], c2 = c[8 + row];
        c[12 + row] += c0 * tx + c1 * ty + c2 * tz;
        c[row] = c0 * sx;
        c[4 + row] = c1 * sy;
        c[8 + row] = c2 * sz;
    }
}

ORIONVK_GL_API void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    State& s = ORIONVK_GL_CTX();
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len == 0.f) return;  // no axis: u is undefined; nothing sensible to multiply
    const float ux = x / len, uy = y / len, uz = z / len;
    const float a = angle * (std::numbers::pi_v<float> / 180.f);
    const float c = std::cos(a), sn = std::sin(a), ic = 1.f - c;
    // R = uu^T (1 - c) + c I + sin(a) S, S = [[0,-z,y],[z,0,-x],[-y,x,0]]; rIJ = row I, column J
    const float r00 = ux * ux * ic + c, r10 = uy * ux * ic + uz * sn, r20 = uz * ux * ic - uy * sn;
    const float r01 = ux * uy * ic - uz * sn, r11 = uy * uy * ic + c, r21 = uz * uy * ic + ux * sn;
    const float r02 = ux * uz * ic + uy * sn, r12 = uy * uz * ic - ux * sn, r22 = uz * uz * ic + c;
    // C * R: columns 0..2 of C change, column 3 does not.
    float* m = current(s);
    for (int row = 0; row < 4; ++row) {
        const float c0 = m[row], c1 = m[4 + row], c2 = m[8 + row];
        m[row] = c0 * r00 + c1 * r10 + c2 * r20;
        m[4 + row] = c0 * r01 + c1 * r11 + c2 * r21;
        m[8 + row] = c0 * r02 + c1 * r12 + c2 * r22;
    }
}

ORIONVK_GL_API void glTranslatef(GLfloat x, GLfloat y, GLfloat z) { translate(ORIONVK_GL_CTX(), x, y, z); }
ORIONVK_GL_API void glTranslated(GLdouble x, GLdouble y, GLdouble z) {
    translate(ORIONVK_GL_CTX(), float(x), float(y), float(z));
}
ORIONVK_GL_API void glScalef(GLfloat x, GLfloat y, GLfloat z) { scale(ORIONVK_GL_CTX(), x, y, z); }
ORIONVK_GL_API void glScaled(GLdouble x, GLdouble y, GLdouble z) {
    scale(ORIONVK_GL_CTX(), float(x), float(y), float(z));
}

void orionvk::gl::matrix_push(State& s) {
    const Top t = top(s);
    if (*t.depth == kMatrixDepth - 1) return set_error(s, GL_STACK_OVERFLOW, "glPushMatrix");
    t.stack[*t.depth + 1] = t.stack[*t.depth];
    ++*t.depth;
}

void orionvk::gl::matrix_pop(State& s) {
    const Top t = top(s);
    if (*t.depth == 0) return set_error(s, GL_STACK_UNDERFLOW, "glPopMatrix");
    --*t.depth;
    s.dirty |= t.bit;
}

ORIONVK_GL_API void glPushMatrix() {
    State& s = ORIONVK_GL_CTX();
    if (s.compiling) [[unlikely]] return list_push(s);  // D57
    matrix_push(s);
}

ORIONVK_GL_API void glPopMatrix() {
    State& s = ORIONVK_GL_CTX();
    if (s.compiling) [[unlikely]] return list_pop(s);  // D57
    matrix_pop(s);
}
