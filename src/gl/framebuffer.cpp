// S7 framebuffer / renderbuffer objects (glspec30 4.4) and framebuffer / texture reads (4.3.2 ReadPixels, 3.9.3
// CopyTexSubImage2D, 6.1.4 GetTexImage). Decisions: D73, D74, D76, D78, D79, D82.
#include "gl/framebuffer.hpp"

#include <cstring>

#include "egl/egl.hpp"
#include "gl/entry.hpp"
#include "gl/geometry.hpp"

namespace orionvk::gl {

namespace {

struct Renderbuffer {
    bool used;
    Image img;
};

PodVec<Fbo> g_fbos;  // index = name; 0 = the default framebuffer (unused entry)
PodVec<GLuint> g_free_fbos;
PodVec<Renderbuffer> g_rbs;
PodVec<GLuint> g_free_rbs;
PodVec<VkBufferImageCopy> g_regions;  // D82 transpose scratch

[[gnu::noinline]] void log_once([[maybe_unused]] const char* what) {
#if ORIONVK_VK_DEBUG
    static const char* logged[16];
    static int n = 0;
    for (int i = 0; i < n; ++i)
        if (logged[i] == what) return;
    if (n < 16) logged[n++] = what;
    ORIONVK_LOGW("%s", what);
#endif
}

template <class T>
T& grow_to(PodVec<T>& v, GLuint name) {
    if (name >= v.size()) {
        const std::uint32_t old = v.size();
        v.resize(name + 1);
        std::memset(&v[old], 0, sizeof(T) * (name + 1 - old));
    }
    return v[name];
}

template <class T>
GLuint gen_name(PodVec<T>& v, PodVec<GLuint>& free) {
    if (v.empty()) grow_to(v, 0);
    while (!free.empty()) {
        const GLuint f = free.back();
        free.pop_back();
        if (!v[f].used) return f;
    }
    return v.size();
}

void destroy_fb(VkFramebuffer fb) {
    if (!fb) return;
    egl::g.ring.defer([](std::uint64_t f, std::uint64_t, std::uint64_t) {
        vk::vkd.vkDestroyFramebuffer(vk::core.device, vk::bits_handle<VkFramebuffer>(f), nullptr);
    }, vk::handle_bits(fb));
}

Renderbuffer* rb_object(GLuint name) { return name && name < g_rbs.size() && g_rbs[name].used ? &g_rbs[name] : nullptr; }

GLenum status_of(const Fbo& f) {
    // glspec30 4.4.4: at least one image attached; every attachment complete; the draw buffer (COLOR_ATTACHMENT0)
    // has an image. Attachments at a texture level other than 0 are not supported here.
    if (!f.color && !f.depth) return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
    if (f.color) {
        const Texture* t = texture_object(f.color);
        if (!t || !(t->defined & 1) || !t->img.image) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        if (f.color_level != 0) return GL_FRAMEBUFFER_UNSUPPORTED;
    }
    if (f.depth) {
        const Renderbuffer* r = rb_object(f.depth);
        if (!r || !r->img.image) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    }
    if (!f.color) return GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER;
    return GL_FRAMEBUFFER_COMPLETE;
}

// ---- read sources ----------------------------------------------------------------------------------------
struct Source {
    VkImage image;
    VkFormat format;
    VkExtent2D phys;
    vk::Rotation rot;
    bool flip;              // default framebuffer: GL rows bottom-up, logical Vulkan rows top-down (D73)
    std::uint32_t lw, lh;   // logical size (GL window)
    VkImageLayout* track;   // default framebuffer color layout
    Texture* tex;           // offscreen: texture image (rest SHADER_READ_ONLY)
    std::uint32_t level;
};

bool read_source(const State& s, Source& out) {
    out = Source{};
    if (s.framebuffer) {
        Target t{};
        GLenum st;
        if (!fbo_target(s.framebuffer, t, &st)) return false;
        out = {t.color, t.color_format, t.physical, vk::Rotation::R0, false, t.physical.width, t.physical.height,
               nullptr, t.tex, 0};
        return true;
    }
    egl::DefaultTarget d{};
    if (!egl::default_target(egl::g.read, d)) return false;
    out = {d.image, d.format, d.physical, d.rotation, true, d.logical.width, d.logical.height, d.layout, nullptr, 0};
    return true;
}

// Physical pixel of GL window pixel (gx, gy).
void to_phys(const Source& s, std::int32_t gx, std::int32_t gy, std::int32_t& px, std::int32_t& py) {
    if (!s.flip) {
        px = gx;
        py = gy;
        return;
    }
    const vk::Rect r = vk::to_physical(s.rot, {gx, std::int32_t(s.lh) - 1 - gy, 1, 1}, s.phys);
    px = r.x;
    py = r.y;
}

void source_to_src(const Source& s, VkCommandBuffer cmd) {
    if (s.tex) {
        s.tex->used_serial = egl::g.ring.serial();
        image_barrier(cmd, s.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, s.tex->img.levels,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    } else if (*s.track != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        image_barrier(cmd, s.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, *s.track, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        *s.track = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;  // the next pass moves it back (draw.cpp)
    }
}

void source_done(const Source& s, VkCommandBuffer cmd) {
    if (s.tex)
        image_barrier(cmd, s.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, s.tex->img.levels,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// D76: copies the physical rect (bx, by, bw, bh) of the source into host memory, waits for it, then calls
// out(i, j) for GL pixel offsets; the bytes stay valid until the function returns.
struct Readback {
    VkBuffer buffer;
    VmaAllocation alloc;
    const std::uint8_t* ptr;
};

[[gnu::noinline]] bool readback(const Source& s, std::int32_t bx, std::int32_t by, std::uint32_t bw, std::uint32_t bh,
                                Readback& rb) {
    rb = Readback{};
    const VkCommandBuffer cmd = frame_transfer_cmd();
    if (!cmd) return false;
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = VkDeviceSize(bw) * bh * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(vk::core.vma, &bi, &ai, &rb.buffer, &rb.alloc, &info) != VK_SUCCESS) {
        ORIONVK_LOGE("read-back buffer failed");
        return false;
    }
    source_to_src(s, cmd);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, s.level, 0, 1};
    r.imageOffset = {bx, by, 0};
    r.imageExtent = {bw, bh, 1};
    vk::vkd.vkCmdCopyImageToBuffer(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &r);
    source_done(s, cmd);
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk::vkd.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr,
                                 0, nullptr);
    egl::flush_wait();
    vmaInvalidateAllocation(vk::core.vma, rb.alloc, 0, VK_WHOLE_SIZE);
    rb.ptr = static_cast<const std::uint8_t*>(info.pMappedData);
    return true;
}

void readback_free(Readback& rb) {
    if (rb.buffer) vmaDestroyBuffer(vk::core.vma, rb.buffer, rb.alloc);  // the GPU finished with it (flush_wait)
    rb = Readback{};
}

// Reads GL window rect (x, y, w, h) of `s` into `pixels` (BGRA, rows bottom-up as GL packs them); pixels outside
// the source are left untouched.
void read_rect(const Source& s, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h, std::uint8_t* pixels) {
    std::int32_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    std::int32_t x1 = x + w > std::int32_t(s.lw) ? std::int32_t(s.lw) : x + w;
    std::int32_t y1 = y + h > std::int32_t(s.lh) ? std::int32_t(s.lh) : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    std::int32_t ax, ay, bx, by;
    to_phys(s, x0, y0, ax, ay);
    to_phys(s, x1 - 1, y1 - 1, bx, by);
    const std::int32_t px = ax < bx ? ax : bx, py = ay < by ? ay : by;
    const std::uint32_t pw = std::uint32_t((ax < bx ? bx - ax : ax - bx) + 1);
    const std::uint32_t ph = std::uint32_t((ay < by ? by - ay : ay - by) + 1);
    Readback rb{};
    if (!readback(s, px, py, pw, ph, rb)) return;
    const bool swap = s.format != VK_FORMAT_B8G8R8A8_UNORM;  // the request is BGRA (only format accepted)
    for (std::int32_t gy = y0; gy < y1; ++gy) {
        for (std::int32_t gx = x0; gx < x1; ++gx) {
            std::int32_t qx, qy;
            to_phys(s, gx, gy, qx, qy);
            const std::uint8_t* src = rb.ptr + (std::size_t(qy - py) * pw + std::size_t(qx - px)) * 4;
            std::uint8_t* dst = pixels + (std::size_t(gy - y) * std::size_t(w) + std::size_t(gx - x)) * 4;
            dst[0] = src[swap ? 2 : 0];
            dst[1] = src[1];
            dst[2] = src[swap ? 0 : 2];
            dst[3] = src[3];
        }
    }
    readback_free(rb);
}

// D82: GL rect of a 90 / 270 pre-rotated default framebuffer -> temporary image (w x h, GL row order, rows mirrored
// in x when *mirror) through a buffer, one region per GL row (a physical column).
[[gnu::noinline]] bool transpose(const Source& s, VkCommandBuffer cmd, std::int32_t x, std::int32_t y, std::uint32_t w,
                                 std::uint32_t h, VkImage& tmp, bool& mirror) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = VkDeviceSize(w) * h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation bmem = VK_NULL_HANDLE;
    if (vmaCreateBuffer(vk::core.vma, &bi, &ai, &buf, &bmem, nullptr) != VK_SUCCESS) return false;
    egl::g.ring.retire(buf, bmem);
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = s.format;
    ii.extent = {w, h, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocation imem = VK_NULL_HANDLE;
    if (vmaCreateImage(vk::core.vma, &ii, &ai, &tmp, &imem, nullptr) != VK_SUCCESS) return false;
    egl::g.ring.defer([](std::uint64_t img, std::uint64_t mem, std::uint64_t) {
        vmaDestroyImage(vk::core.vma, vk::bits_handle<VkImage>(img), vk::bits_handle<VmaAllocation>(mem));
    }, vk::handle_bits(tmp), vk::handle_bits(imem));
    g_regions.clear();
    std::int32_t dir = 1;
    for (std::uint32_t j = 0; j < h; ++j) {
        std::int32_t px, py, qx, qy;
        to_phys(s, x, y + std::int32_t(j), px, py);
        to_phys(s, x + 1, y + std::int32_t(j), qx, qy);
        dir = w > 1 ? qy - py : 1;
        VkBufferImageCopy r{};
        r.bufferOffset = VkDeviceSize(j) * w * 4;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageOffset = {px, dir > 0 ? py : py - std::int32_t(w) + 1, 0};
        r.imageExtent = {1, w, 1};
        g_regions.push_back(r);
    }
    mirror = dir < 0;
    vk::vkd.vkCmdCopyImageToBuffer(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, g_regions.size(),
                                   g_regions.data());
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vk::vkd.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                                 nullptr, 0, nullptr);
    image_barrier(cmd, tmp, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {w, h, 1};
    vk::vkd.vkCmdCopyBufferToImage(cmd, buf, tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    image_barrier(cmd, tmp, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    return true;
}

}  // namespace

// ---- objects --------------------------------------------------------------------------------------------
Fbo* fbo_object(GLuint name) { return name && name < g_fbos.size() && g_fbos[name].used ? &g_fbos[name] : nullptr; }

bool fbo_target(GLuint name, Target& out, GLenum* status) {
    out = Target{};
    Fbo* f = fbo_object(name);
    if (!f) {
        *status = GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
        return false;
    }
    *status = status_of(*f);
    if (*status != GL_FRAMEBUFFER_COMPLETE) return false;
    Texture* t = texture_object(f->color);
    out.color = t->img.image;
    out.color_view = t->img.view;
    out.color_format = t->img.format;
    out.physical = {t->img.width, t->img.height};
    out.depth_format = VK_FORMAT_UNDEFINED;
    if (const Renderbuffer* r = rb_object(f->depth)) {
        out.depth_view = r->img.view;
        out.depth_format = r->img.format;
        // Differently sized attachments: the intersection is rendered (4.4.4.2).
        if (r->img.width < out.physical.width) out.physical.width = r->img.width;
        if (r->img.height < out.physical.height) out.physical.height = r->img.height;
    }
    out.rotation = vk::Rotation::R0;
    out.offscreen = true;
    out.fbo = f;
    out.tex = t;
    return true;
}

VkFramebuffer fbo_framebuffer(Fbo& f, const Target& t, VkRenderPass rp) {
    const Renderbuffer* r = rb_object(f.depth);
    const std::uint64_t cid = t.tex->img.id, did = r ? r->img.id : 0;
    if (f.fb && f.fb_color == cid && f.fb_depth == did) return f.fb;
    destroy_fb(f.fb);
    f.fb = VK_NULL_HANDLE;
    const VkImageView views[2] = {t.color_view, t.depth_view};
    VkFramebufferCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = rp;
    fi.attachmentCount = t.depth_view ? 2 : 1;
    fi.pAttachments = views;
    fi.width = t.physical.width;
    fi.height = t.physical.height;
    fi.layers = 1;
    if (vk::vkd.vkCreateFramebuffer(vk::core.device, &fi, nullptr, &f.fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    f.fb_color = cid;
    f.fb_depth = did;
    return f.fb;
}

void fbo_texture_deleted(State& s, GLuint name) {
    for (Fbo& f : g_fbos) {
        if (!f.used || f.color != name) continue;
        if (s.framebuffer && &f == fbo_object(s.framebuffer)) {  // the open pass may render into it
            target_changing();
            s.dirty |= kDirtyTarget | kDirtyViewport;
        }
        f.color = 0;
    }
}

void framebuffers_shutdown() {
    const VkDevice dev = vk::core.device;
    if (dev) {
        for (Fbo& f : g_fbos)
            if (f.fb) vk::vkd.vkDestroyFramebuffer(dev, f.fb, nullptr);
        for (Renderbuffer& r : g_rbs) {
            if (r.img.view) vk::vkd.vkDestroyImageView(dev, r.img.view, nullptr);
            if (r.img.image) vmaDestroyImage(vk::core.vma, r.img.image, r.img.mem);
        }
    }
    g_fbos.reset();
    g_free_fbos.reset();
    g_rbs.reset();
    g_free_rbs.reset();
    g_regions.reset();
}

// ---- framebuffer entry points ------------------------------------------------------------------------------
ORIONVK_GL_API void glGenFramebuffers(GLsizei n, GLuint* framebuffers) {
    ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = gen_name(g_fbos, g_free_fbos);
        Fbo& f = grow_to(g_fbos, name);
        std::memset(&f, 0, sizeof f);
        f.used = true;
        framebuffers[i] = name;
    }
}

ORIONVK_GL_API void glBindFramebuffer(GLenum target, GLuint framebuffer) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_FRAMEBUFFER) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (framebuffer) {
        Fbo& f = grow_to(g_fbos, framebuffer);  // an unused name creates the object (4.4.1)
        if (!f.used) {
            std::memset(&f, 0, sizeof f);
            f.used = true;
        }
    }
    if (s.framebuffer == framebuffer) return;
    target_changing();
    s.framebuffer = framebuffer;
    s.dirty |= kDirtyTarget | kDirtyViewport;
}

ORIONVK_GL_API void glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
    State& s = ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = framebuffers[i];
        Fbo* f = fbo_object(name);
        if (!f) continue;
        if (s.framebuffer == name) {  // 4.4.1: the binding reverts to 0
            target_changing();
            s.framebuffer = 0;
            s.dirty |= kDirtyTarget | kDirtyViewport;
        }
        destroy_fb(f->fb);
        std::memset(f, 0, sizeof *f);
        g_free_fbos.push_back(name);
    }
}

ORIONVK_GL_API GLenum glCheckFramebufferStatus(GLenum target) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_FRAMEBUFFER) {
        ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
        return 0;
    }
    if (!s.framebuffer) return GL_FRAMEBUFFER_COMPLETE;
    const Fbo* f = fbo_object(s.framebuffer);
    return f ? status_of(*f) : GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
}

ORIONVK_GL_API void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                           GLint level) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_FRAMEBUFFER || attachment != GL_COLOR_ATTACHMENT0 || textarget != GL_TEXTURE_2D)
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Fbo* f = fbo_object(s.framebuffer);
    if (!f || (texture && !texture_object(texture))) return ORIONVK_GL_ERROR(s, GL_INVALID_OPERATION);  // 4.4.2.3
    if (f->color == texture && f->color_level == level) return;
    target_changing();  // the open pass may render into the old attachment
    f->color = texture;
    f->color_level = texture ? level : 0;
    s.dirty |= kDirtyTarget | kDirtyViewport;
}

ORIONVK_GL_API void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget,
                                              GLuint renderbuffer) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_FRAMEBUFFER || attachment != GL_DEPTH_ATTACHMENT || renderbuffertarget != GL_RENDERBUFFER)
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Fbo* f = fbo_object(s.framebuffer);
    if (!f || (renderbuffer && !rb_object(renderbuffer))) return ORIONVK_GL_ERROR(s, GL_INVALID_OPERATION);
    if (f->depth == renderbuffer) return;
    target_changing();
    f->depth = renderbuffer;
    f->depth_store = false;
    s.dirty |= kDirtyTarget | kDirtyViewport;
}

// ---- renderbuffer entry points -------------------------------------------------------------------------------
ORIONVK_GL_API void glGenRenderbuffers(GLsizei n, GLuint* renderbuffers) {
    ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = gen_name(g_rbs, g_free_rbs);
        Renderbuffer& r = grow_to(g_rbs, name);
        std::memset(&r, 0, sizeof r);
        r.used = true;
        renderbuffers[i] = name;
    }
}

ORIONVK_GL_API void glBindRenderbuffer(GLenum target, GLuint renderbuffer) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_RENDERBUFFER) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (renderbuffer) {
        Renderbuffer& r = grow_to(g_rbs, renderbuffer);  // an unused name creates the object (4.4.2.1)
        if (!r.used) {
            std::memset(&r, 0, sizeof r);
            r.used = true;
        }
    }
    s.renderbuffer = renderbuffer;
}

ORIONVK_GL_API void glDeleteRenderbuffers(GLsizei n, const GLuint* renderbuffers) {
    State& s = ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = renderbuffers[i];
        Renderbuffer* r = rb_object(name);
        if (!r) continue;
        if (s.renderbuffer == name) s.renderbuffer = 0;  // 4.4.2.1
        bool attached = false;
        for (Fbo& f : g_fbos)
            if (f.used && f.depth == name) {
                attached |= s.framebuffer && &f == fbo_object(s.framebuffer);
                f.depth = 0;  // detached (every framebuffer: shared objects, D36)
            }
        if (attached) {
            target_changing();
            s.dirty |= kDirtyTarget | kDirtyViewport;
        }
        retire_image(r->img);
        r->used = false;
        g_free_rbs.push_back(name);
    }
}

ORIONVK_GL_API void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_RENDERBUFFER || internalformat != GL_DEPTH_COMPONENT24) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Renderbuffer* r = rb_object(s.renderbuffer);
    if (!r) return ORIONVK_GL_ERROR(s, GL_INVALID_OPERATION);
    if (width <= 0 || height <= 0) {
        log_once("glRenderbufferStorage with an empty size: no image");
        retire_image(r->img);
        return;
    }
    if (r->img.image && r->img.width == std::uint32_t(width) && r->img.height == std::uint32_t(height)) return;
    // A framebuffer the old image belongs to may have a pass open on it.
    if (s.framebuffer && fbo_object(s.framebuffer) && fbo_object(s.framebuffer)->depth == s.renderbuffer)
        target_changing();
    retire_image(r->img);
    if (!create_image(vk::core.depth_format, std::uint32_t(width), std::uint32_t(height), 1, true, r->img))  // D79
        ORIONVK_LOGE("renderbuffer %dx%d could not be created", width, height);
    for (Fbo& f : g_fbos)
        if (f.used && f.depth == s.renderbuffer) f.depth_store = false;  // new contents: D74 starts over
    s.dirty |= kDirtyTarget | kDirtyViewport;
}

// ---- reads ------------------------------------------------------------------------------------------------------
ORIONVK_GL_API void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type,
                                 void* pixels) {
    State& s = ORIONVK_GL_CTX();
    if (format != GL_BGRA || type != GL_UNSIGNED_INT_8_8_8_8_REV) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (s.framebuffer && glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return ORIONVK_GL_ERROR(s, GL_INVALID_FRAMEBUFFER_OPERATION);  // 4.3.2
    Source src{};
    if (width <= 0 || height <= 0 || !pixels || !read_source(s, src)) return;
    // Pixel pack: 4-byte pixels, so PACK_ALIGNMENT (1 or 4) never pads a row.
    read_rect(src, x, y, width, height, static_cast<std::uint8_t*>(pixels));
}

ORIONVK_GL_API void glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void* pixels) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_2D || format != GL_BGRA || type != GL_UNSIGNED_INT_8_8_8_8_REV)
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Texture* t = texture_object(s.unit[s.active_unit].texture);
    if (!t || level < 0 || level >= GLint(kMaxLevels) || !(t->defined & (1u << level)) || !pixels) return;
    Source src{};
    src.image = t->img.image;
    src.format = t->img.format;
    src.lw = (t->img.width >> level) ? (t->img.width >> level) : 1;
    src.lh = (t->img.height >> level) ? (t->img.height >> level) : 1;
    src.phys = {src.lw, src.lh};
    src.tex = t;
    src.level = std::uint32_t(level);
    read_rect(src, 0, 0, GLint(src.lw), GLint(src.lh), static_cast<std::uint8_t*>(pixels));
}

ORIONVK_GL_API void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
                                        GLsizei width, GLsizei height) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_2D) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (s.framebuffer && glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return ORIONVK_GL_ERROR(s, GL_INVALID_FRAMEBUFFER_OPERATION);
    Texture* t = texture_object(s.unit[s.active_unit].texture);
    if (width <= 0 || height <= 0) return;
    if (!t || level < 0 || level >= GLint(kMaxLevels) || !(t->defined & (1u << level)) || xoffset < 0 || yoffset < 0) {
        log_once("glCopyTexSubImage2D outside the texture's images: ignored");
        return;
    }
    const std::uint32_t lw = (t->img.width >> level) ? (t->img.width >> level) : 1;
    const std::uint32_t lh = (t->img.height >> level) ? (t->img.height >> level) : 1;
    Source src{};
    if (std::uint32_t(xoffset + width) > lw || std::uint32_t(yoffset + height) > lh || !read_source(s, src)) return;
    if (x < 0 || y < 0 || std::uint32_t(x + width) > src.lw || std::uint32_t(y + height) > src.lh) {
        log_once("glCopyTexSubImage2D reads outside the framebuffer: ignored");
        return;
    }
    if (src.image == t->img.image) {
        log_once("glCopyTexSubImage2D from the texture's own image: ignored");
        return;
    }
    const VkCommandBuffer cmd = frame_transfer_cmd();
    if (!cmd) return;
    const std::uint32_t w = std::uint32_t(width), h = std::uint32_t(height);
    source_to_src(src, cmd);
    t->used_serial = egl::g.ring.serial();  // written in the frame command buffer: later uploads stay after it
    texture_to_dst(*t, cmd, true);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, std::uint32_t(level), 0, 1};
    b.dstOffsets[0] = {xoffset, yoffset, 0};
    b.dstOffsets[1] = {xoffset + width, yoffset + height, 1};
    VkImage from = src.image;
    if (src.flip && vk::swaps_axes(src.rot)) {  // D82
        VkImage tmp = VK_NULL_HANDLE;
        bool mirror = false;
        if (!transpose(src, cmd, x, y, w, h, tmp, mirror)) {
            ORIONVK_LOGE("glCopyTexSubImage2D: transpose resources failed");
            texture_inline_done(*t, cmd);
            return;
        }
        from = tmp;
        b.srcOffsets[0] = {mirror ? width : 0, 0, 0};
        b.srcOffsets[1] = {mirror ? 0 : width, height, 1};
    } else {
        // Corners of the GL rect in physical pixels; a reversed pair mirrors the blit (D78: y flip, 180 degrees).
        std::int32_t ax, ay, bx, by;
        to_phys(src, x, y, ax, ay);
        to_phys(src, x + width - 1, y + height - 1, bx, by);
        b.srcOffsets[0] = {ax <= bx ? ax : ax + 1, ay <= by ? ay : ay + 1, 0};
        b.srcOffsets[1] = {ax <= bx ? bx + 1 : bx, ay <= by ? by + 1 : by, 1};
    }
    const bool identity = b.srcOffsets[0].x < b.srcOffsets[1].x && b.srcOffsets[0].y < b.srcOffsets[1].y;
    const VkImageLayout from_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (identity && src.format == t->img.format) {
        VkImageCopy c{};
        c.srcSubresource = b.srcSubresource;
        c.dstSubresource = b.dstSubresource;
        c.srcOffset = b.srcOffsets[0];
        c.dstOffset = b.dstOffsets[0];
        c.extent = {w, h, 1};
        vk::vkd.vkCmdCopyImage(cmd, from, from_layout, t->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    } else {
        vk::vkd.vkCmdBlitImage(cmd, from, from_layout, t->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                               VK_FILTER_NEAREST);
    }
    texture_inline_done(*t, cmd);
    source_done(src, cmd);
}

}  // namespace orionvk::gl
