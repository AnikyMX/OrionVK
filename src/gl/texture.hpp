#pragma once
// S7 texture objects (glspec30 3.9) and the GPU images behind textures and renderbuffers. Shared object
// namespace (D36). Decisions: D70 descriptor sets, D71 image formats, D72 upload scheduling, D75 GL_CLAMP,
// D77 image lifetime, D80 proxy, D81 staging, D83 usage.
//
// Layouts: a texture image rests in SHADER_READ_ONLY_OPTIMAL (also while it is an FBO color attachment between
// passes); a renderbuffer rests in DEPTH_STENCIL_ATTACHMENT_OPTIMAL. Every transfer moves it out and back.
#include <cstdint>

#include "gl/state.hpp"
#include "vk/vma.hpp"

namespace orionvk::gl {

constexpr std::uint32_t kMaxLevels = 16;

// One GPU image + its full view.
struct Image {
    VkImage image;
    VmaAllocation mem;
    VkImageView view;
    VkFormat format;
    std::uint32_t width, height, levels;
    std::uint64_t id;  // unique per created image (descriptor-cache key); 0 = none
};

struct Texture {
    bool used;              // generated or bound, not deleted
    bool complete;          // glspec30 3.9.10 / 3.9.14 (cached)
    // Parameters (glspec30 table 6.20 initial values).
    GLenum min_filter, mag_filter, wrap_s, wrap_t;
    float min_lod, max_lod, lod_bias;
    GLint max_level;
    // Images.
    std::uint32_t defined;  // bit l: level l has an image of the size level 0 implies
    Image img;              // img.width / height = level 0 (0: no image)
    std::uint64_t used_serial;  // frame that last used the image on the GPU (draw, pass, copy) (D72)
    std::uint64_t pending;      // upload batch the image waits in, in TRANSFER_DST (texture.cpp)
    VkSampler sampler;          // VK_NULL_HANDLE: rebuild from the parameters
};

// Bumped by every change that alters what a draw sees through a binding (image, completeness, sampler).
extern std::uint32_t texture_generation;

Texture* texture_object(GLuint name);  // nullptr: no such object
// A unit enabled for TEXTURE_2D with this binding samples it; otherwise it is as if texturing were
// disabled for the unit (glspec30 3.9.14, 3.9.1 null texture).
bool texture_usable(GLuint name);

// The texture descriptor set (set 1) for the units of `s` (white where a unit does not sample). Marks the
// sampled textures used by the current frame. VK_NULL_HANDLE on failure (logged).
VkDescriptorSet texture_set(const State& s);

// Images (texture.cpp). create_image: color (texture, D83 usage) or depth (renderbuffer); the initial layout
// transition is recorded in the frame upload command buffer. retire_image: freed after the frame (D55).
bool create_image(VkFormat format, std::uint32_t w, std::uint32_t h, std::uint32_t levels, bool depth, Image& out);
void retire_image(Image& img);

// Barrier helper.
void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, std::uint32_t level,
                   std::uint32_t levels, VkImageLayout from, VkImageLayout to);

// Image format for a data format (D71): GL_BGRA -> B8G8R8A8 (R8G8B8A8 on the fallback), else R8G8B8A8.
VkFormat color_format(GLenum data_format);
// Copies w x h pixels of `src` (memory order `src_format`, GL_RGBA / GL_BGRA) into `dst` laid out as
// `dst_format` (VkFormat), swapping R and B when they differ. Row strides in bytes.
void convert_pixels(const std::uint8_t* src, std::size_t src_stride, GLenum src_format, std::uint8_t* dst,
                    std::size_t dst_stride, VkFormat dst_format, std::uint32_t w, std::uint32_t h);

// Command buffer for a transfer touching `t` (D72): the upload command buffer when no draw of this frame used
// it, else the frame command buffer with the render pass ended. *inline_ set accordingly.
VkCommandBuffer texture_transfer_cmd(Texture& t, bool* inline_);
// Moves a rest-layout texture into TRANSFER_DST for an upload on `cmd` (batched in the upload command buffer).
void texture_to_dst(Texture& t, VkCommandBuffer cmd, bool inline_);
// After an inline upload: back to rest.
void texture_inline_done(Texture& t, VkCommandBuffer cmd);

// Recorded right before the frame's command buffers are submitted (EGL flush / swap / D76): every image left
// in TRANSFER_DST by batched uploads goes back to its rest layout.
void textures_before_submit();
void textures_shutdown();  // device idle
void textures_init_formats();  // eglInitialize (D71)

// Test hooks.
extern bool force_rgba_fallback;  // D71 fallback path (set before eglInitialize)
std::uint32_t texture_set_count();
std::uint64_t staging_dedicated_count();  // D81 dedicated staging buffers created

}  // namespace orionvk::gl
