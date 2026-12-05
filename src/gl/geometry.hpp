#pragma once
// S5 geometry: every draw (immediate mode, client arrays, VBOs, display lists) becomes a DrawPacket in
// the list of the frame being recorded (D51). S6 turns packets into pipelines + vkCmdDraw.
//
// Decisions: D52 draw modes, D53 quads through one shared uint32 index buffer, D54 client arrays copied
// verbatim (one memcpy when interleaved), D55 glBufferData orphans, D56 static memory, D57 display
// lists, D58 immediate-mode layout, D59 matrix snapshots + dirty-mask hook.
#include <cstdint>

#include "core/podvec.hpp"
#include "gl/state.hpp"
#include "vk/vma.hpp"

namespace orionvk::gl {

// Vertex fetch: binding = buffer range read with `stride`; already offset to the draw's first vertex,
// so every packet draws vertices [0, count).
struct VertexBinding {
    VkBuffer buffer;
    VkDeviceSize offset;
    std::uint32_t stride;
};

// One fixed-function attribute (index = ArrayIndex). Integer handling follows glspec30 table 2.4:
// vertex / texcoord cast, normal / color normalize (S6 picks the VkFormat).
struct VertexAttr {
    std::uint8_t binding;
    std::uint8_t size;     // values per vertex
    GLenum type;           // GL_BYTE .. GL_FLOAT
    std::uint32_t offset;  // within the binding's stride
};

struct Geometry {
    GLenum mode;             // GL_LINES .. GL_QUADS (D52)
    std::uint32_t count;     // vertices (QUADS: a multiple of 4)
    std::uint8_t attr_mask;  // bit i = attr[i] comes from a binding; others use the packet's current values
    std::uint8_t n_bindings;
    VertexBinding bind[kArrayCount];
    VertexAttr attr[kArrayCount];
};

// Matrix snapshot (D59): tops of every stack, written to the frame arena when one changed.
struct Matrices {
    Mat4 modelview;
    Mat4 projection;
    Mat4 texture[kUnits];
};

struct DrawPacket {
    Geometry geo;
    VkBuffer index_buffer;      // QUADS: the shared quad index buffer (D53); else VK_NULL_HANDLE
    std::uint32_t index_count;  // QUADS: count / 4 * 6
    float color[4];             // current values for attributes not in geo.attr_mask
    float normal[3];
    float texcoord[kUnits][4];
    VkBuffer matrices;          // Matrices snapshot
    VkDeviceSize matrices_offset;
    std::uint32_t dirty;        // State::dirty since the previous packet (D59 hook for S6)
};

// Packets of the frame being recorded (cleared when the next frame begins).
const PodVec<DrawPacket>& frame_packets();

// Shared object namespace (D36): buffers + display lists + the quad index buffer. Called by EGL before
// the Vulkan core goes away (eglTerminate); frees everything and forgets every name.
void objects_shutdown();

// Internal: used by geometry.cpp / objects.cpp / matrix.cpp.
std::uint32_t type_size(GLenum type);
// Vertices forming whole primitives (glspec30 2.6.1: incomplete primitives are ignored).
std::uint32_t usable_count(GLenum mode, std::uint32_t n);
// Emits a packet for `g` (bindings filled) with the current values and matrices of `s`.
void emit(State& s, const Geometry& g);
VkBuffer buffer_storage(GLuint name);  // VK_NULL_HANDLE: no storage
VkDeviceSize buffer_size(GLuint name);
// Display-list recording (objects.cpp), called while s.compiling.
void list_draw(State& s, GLenum mode, GLint first, GLsizei count);
void list_push(State& s);
void list_pop(State& s);
void list_mult(State& s, const GLfloat* m);
// Debug builds: an entry point called while compiling that is neither recorded nor executed
// immediately per glspec30 5.5 (D57); logs once per name.
void list_debug_check(const char* fn);

// Client-array capture (geometry.cpp) into the frame arena, or, with to_list, into the display list being
// compiled (bindings then hold offsets into the list's data; buffer handles are set at glEndList).
// Returns false (nothing to draw) if no vertex array is enabled, or, with to_list, if an enabled array
// reads from a buffer object (D57: not reached while compiling).
bool capture(const State& s, GLint first, std::uint32_t count, bool to_list, Geometry& g);
// Compile-time vertex data of the list being compiled (objects.cpp): 16-byte aligned, offset returned.
std::uint32_t list_alloc(std::uint32_t size);
std::uint8_t* list_data();

}  // namespace orionvk::gl
