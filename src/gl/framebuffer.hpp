#pragma once
// S7 framebuffer and renderbuffer objects (glspec30 4.4), draw targets, and the transfers that read a framebuffer
// (glReadPixels, glCopyTexSubImage2D) or a texture (glGetTexImage). Decisions: D73 orientation, D74 adaptive depth
// store, D76 read-backs, D78 / D82 copies, D79 renderbuffer format.
#include <cstdint>

#include "gl/texture.hpp"
#include "vk/prerotate.hpp"

namespace orionvk::gl {

struct Fbo {
    bool used;
    GLuint color;          // texture attached to COLOR_ATTACHMENT0 (0: none)
    GLint color_level;
    GLuint depth;          // renderbuffer attached to DEPTH_ATTACHMENT (0: none)
    bool depth_store;      // D74: STORE once a pass began with depth LOAD
    VkFramebuffer fb;      // cached for (color image id, depth image id)
    std::uint64_t fb_color, fb_depth;
};

// What a render pass draws into.
struct Target {
    VkImage color;
    VkImageView color_view, depth_view;  // depth_view: VK_NULL_HANDLE = no depth buffer
    VkFormat color_format, depth_format;  // depth_format UNDEFINED when there is none
    VkExtent2D physical;
    vk::Rotation rotation;
    bool offscreen;          // FBO (D73: GL row order, rest layout SHADER_READ_ONLY) vs default framebuffer (y flip)
    VkImageLayout* layout;   // default framebuffer only: tracked color layout
    Fbo* fbo;
    Texture* tex;
};

Fbo* fbo_object(GLuint name);
// The FBO `name` as a target; false when it is not complete (sets *status).
bool fbo_target(GLuint name, Target& out, GLenum* status);
// The VkFramebuffer for a target of `fbo` begun with render pass `rp` (created / replaced on attachment change).
VkFramebuffer fbo_framebuffer(Fbo& fbo, const Target& t, VkRenderPass rp);

// Called by glDeleteTextures (3.9.13 / 4.4.2.3): detaches `name` from every framebuffer object.
void fbo_texture_deleted(State& s, GLuint name);
void framebuffers_shutdown();  // device idle

}  // namespace orionvk::gl
