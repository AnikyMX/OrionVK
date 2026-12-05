#pragma once
// Helpers shared by the GL entry-point TUs. Entry points are extern "C", hidden (D12: reached only
// through glXGetProcAddress); their signatures follow the ABI column of docs/gl_exports.txt.
#include <cstdlib>
#include <cstring>

#include "core/log.hpp"
#include "gl/api.hpp"
#include "gl/state.hpp"

#define ORIONVK_GL_API extern "C" [[gnu::visibility("hidden")]]

namespace orionvk::gl {

void list_debug_check(const char* fn);  // objects.cpp

// D45: no check in Release; Debug aborts with the entry point's name.
[[gnu::always_inline]] inline State& ctx([[maybe_unused]] const char* fn) {
#if ORIONVK_VK_DEBUG
    if (!cur) {
        ORIONVK_LOGF("%s called with no current context", fn);
        std::abort();
    }
    if (cur->compiling) list_debug_check(fn);  // D57
#endif
    return *cur;
}

// Compare-and-set (D46): writes and marks `bit` dirty only on a change.
template <class T>
[[gnu::always_inline]] inline void set(State& s, T& field, T value, std::uint32_t bit) {
    if (field != value) {
        field = value;
        s.dirty |= bit;
    }
}
inline void set4(State& s, float (&field)[4], const float* v, std::uint32_t bit) {
    if (std::memcmp(field, v, sizeof field) != 0) {
        std::memcpy(field, v, sizeof field);
        s.dirty |= bit;
    }
}
// Scalar form for hot setters: no array on the stack (no stack-protector canary).
[[gnu::always_inline]] inline void set4(State& s, float (&f)[4], float a, float b, float c, float d,
                                        std::uint32_t bit) {
    if (f[0] != a || f[1] != b || f[2] != c || f[3] != d) {
        f[0] = a;
        f[1] = b;
        f[2] = c;
        f[3] = d;
        s.dirty |= bit;
    }
}

inline float clamp01(float v) { return v < 0.f ? 0.f : v > 1.f ? 1.f : v; }

// Matrix helpers (matrix.cpp).
void mat_identity(Mat4& m);
void mat_mul(Mat4& c, const Mat4& a, const Mat4& b);  // c = a * b (c may alias a)
void mat_mul(float* c, const float* a, const float* b);  // same, raw column-major arrays
bool mat_inverse(Mat4& out, const Mat4& m);           // false if singular
// out = M * v (column vector).
void mat_xform(float out[4], const Mat4& m, const float v[4]);

// Matrix stack operations shared by the entry points and display-list replay (matrix.cpp).
void matrix_push(State& s);
void matrix_pop(State& s);
void matrix_mult(State& s, const GLfloat* m);

inline const Mat4& modelview_top(const State& s) { return s.modelview[s.modelview_depth]; }

}  // namespace orionvk::gl

#define ORIONVK_GL_CTX() ::orionvk::gl::ctx(__func__)
#define ORIONVK_GL_ERROR(s, e) ::orionvk::gl::set_error((s), (e), __func__)
