// S7 texture objects (glspec30 3.9), GPU images, samplers, the texture descriptor cache (D70) and texture uploads
// (D71, D72, D77, D80, D81, D83). Entry points: glGenTextures, glDeleteTextures, glBindTexture, glTexParameteri/f,
// glTexImage2D, glTexSubImage2D, glGetTexLevelParameteriv.
#include "gl/texture.hpp"

#include <cstring>

#include "egl/egl.hpp"
#include "gl/entry.hpp"
#include "gl/ff.hpp"
#include "gl/framebuffer.hpp"
#include "gl/geometry.hpp"

namespace orionvk::gl {

std::uint32_t texture_generation = 1;
bool force_rgba_fallback = false;

namespace {

constexpr VkDeviceSize kDedicatedStaging = 1u << 20;  // D81
constexpr std::uint32_t kSetsPerPool = 256;

PodVec<Texture> g_tex;  // index = name; 0 = the default texture object
PodVec<GLuint> g_free;
std::uint64_t g_next_id = 1;
std::uint64_t g_staging_dedicated = 0;

// D71: BGRA data stored as B8G8R8A8 unless the device lacks a needed feature.
int g_bgra_ok = -1;  // -1 unknown

// Upload batch (D72): images left in TRANSFER_DST in the open upload command buffer.
struct PendingImage {
    VkImage image;
    std::uint32_t levels;
};
PodVec<PendingImage> g_pending;
std::uint64_t g_batch = 1;

// Proxy (D80): level parameters of the last PROXY_TEXTURE_2D specification.
std::uint32_t g_proxy_w[kMaxLevels], g_proxy_h[kMaxLevels];

// Samplers (never destroyed before shutdown; few distinct parameter sets).
struct SamplerKey {
    std::uint8_t mag, min, mip, u, v, pad[3];
    float min_lod, max_lod, bias;
};
struct SamplerEntry {
    SamplerKey key;
    VkSampler sampler;
};
PodVec<SamplerEntry> g_samplers;

// White 1x1 image for units that do not sample (keeps every descriptor valid).
Image g_white{};
VkSampler g_white_sampler = VK_NULL_HANDLE;

// Descriptor cache (D70): (image id, sampler) x 4 -> set. Invalidated as a whole when a texture image goes away
// (its pools retire with the frame).
struct SetEntry {
    std::uint64_t ids[kUnits];
    VkSampler samplers[kUnits];
    VkDescriptorSet set;
    bool used;
};
PodVec<SetEntry> g_sets;  // open addressing, power-of-two size
std::uint32_t g_set_count = 0;
PodVec<VkDescriptorPool> g_pools;
std::uint32_t g_pool_left = 0;
// Scratch of texture_set (statics: no arrays on the draw path's stack).
SetEntry g_probe;
VkImageView g_views[kUnits];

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

void init_texture(Texture& t) {
    std::memset(&t, 0, sizeof t);
    t.min_filter = GL_NEAREST_MIPMAP_LINEAR;  // glspec30 table 6.20
    t.mag_filter = GL_LINEAR;
    t.wrap_s = t.wrap_t = GL_REPEAT;
    t.min_lod = -1000.f;
    t.max_lod = 1000.f;
    t.max_level = 1000;
}

Texture& object(GLuint name) {  // creates (glspec30 3.9.13: binding an unused name creates the object)
    if (g_tex.empty()) {
        g_tex.resize(1);
        init_texture(g_tex[0]);
        g_tex[0].used = true;
    }
    if (name >= g_tex.size()) {
        const std::uint32_t old = g_tex.size();
        g_tex.resize(name + 1);
        for (std::uint32_t i = old; i <= name; ++i) init_texture(g_tex[i]);
    }
    Texture& t = g_tex[name];
    if (!t.used) {
        init_texture(t);
        t.used = true;
    }
    return t;
}

bool mipmapped(GLenum min) { return min != GL_NEAREST && min != GL_LINEAR; }
std::uint32_t log2_floor(std::uint32_t v) {
    std::uint32_t r = 0;
    while (v >>= 1) ++r;
    return r;
}

void update_complete(Texture& t) {
    bool c = t.img.width && t.img.height && (t.defined & 1);
    if (c && mipmapped(t.min_filter)) {
        std::uint32_t q = log2_floor(t.img.width > t.img.height ? t.img.width : t.img.height);
        const std::uint32_t ml = t.max_level < 0 ? 0 : std::uint32_t(t.max_level);
        if (ml < q) q = ml;
        const std::uint32_t need = (q + 1 >= 32) ? ~0u : (1u << (q + 1)) - 1;
        c = (t.defined & need) == need;
    }
    if (c != t.complete) ++texture_generation;
    t.complete = c;
}

void changed(Texture& t) {
    t.sampler = VK_NULL_HANDLE;
    ++texture_generation;
    update_complete(t);
}

// ---- descriptor sets ---------------------------------------------------------------------------------
void invalidate_sets() {
    for (VkDescriptorPool p : g_pools)
        egl::g.ring.defer([](std::uint64_t pool, std::uint64_t, std::uint64_t) {
            vk::vkd.vkDestroyDescriptorPool(vk::core.device, vk::bits_handle<VkDescriptorPool>(pool), nullptr);
        }, vk::handle_bits(p));
    g_pools.clear();
    g_pool_left = 0;
    for (SetEntry& e : g_sets) e.used = false;
    g_set_count = 0;
}

std::uint32_t hash_set(const SetEntry& e) {
    std::uint64_t h = 1469598103934665603ull;
    for (int u = 0; u < kUnits; ++u) {
        h = (h ^ e.ids[u]) * 1099511628211ull;
        h = (h ^ vk::handle_bits(e.samplers[u])) * 1099511628211ull;
    }
    return std::uint32_t(h ^ (h >> 29));
}

[[gnu::noinline]] VkDescriptorSet create_set(const SetEntry& k, const VkImageView* views) {
    const VkDevice dev = vk::core.device;
    if (!g_pool_left) {
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kUnits * kSetsPerPool};
        VkDescriptorPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pi.maxSets = kSetsPerPool;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vk::vkd.vkCreateDescriptorPool(dev, &pi, nullptr, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        g_pools.push_back(pool);
        g_pool_left = kSetsPerPool;
    }
    VkDescriptorSetAllocateInfo da{};
    da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    da.descriptorPool = g_pools.back();
    da.descriptorSetCount = 1;
    da.pSetLayouts = &ff.tex_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vk::vkd.vkAllocateDescriptorSets(dev, &da, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    --g_pool_left;
    VkDescriptorImageInfo img[kUnits];
    for (int u = 0; u < kUnits; ++u) img[u] = {k.samplers[u], views[u], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.descriptorCount = kUnits;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = img;
    vk::vkd.vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    return set;
}

[[gnu::noinline]] void grow_sets() {
    const std::uint32_t cap = g_sets.size() ? g_sets.size() * 2 : 64;
    PodVec<SetEntry> old;
    old.resize(g_sets.size());
    if (g_sets.size()) std::memcpy(old.data(), g_sets.data(), sizeof(SetEntry) * g_sets.size());
    g_sets.clear();
    g_sets.resize(cap);
    for (SetEntry& e : g_sets) e.used = false;
    for (const SetEntry& e : old) {
        if (!e.used) continue;
        std::uint32_t i = hash_set(e) & (cap - 1);
        while (g_sets[i].used) i = (i + 1) & (cap - 1);
        g_sets[i] = e;
    }
}

// ---- samplers (glspec30 3.9.7 / 3.9.8, D75) ----------------------------------------------------------------
[[gnu::noinline]] VkSampler make_sampler(const Texture& t) {
    SamplerKey k{};
    const bool mag_linear = t.mag_filter == GL_LINEAR;
    const GLenum m = t.min_filter;
    const bool min_linear = m == GL_LINEAR || m == GL_LINEAR_MIPMAP_NEAREST || m == GL_LINEAR_MIPMAP_LINEAR;
    k.mag = mag_linear;
    k.min = min_linear;
    if (mag_linear != min_linear && (t.wrap_s == GL_CLAMP || t.wrap_t == GL_CLAMP))
        log_once("GL_CLAMP with different min / mag filtering: the mag filter decides (D75)");
    auto addr = [&](GLenum w) -> std::uint8_t {
        if (w == GL_REPEAT) return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        // GL_CLAMP, table 3.22: NEAREST clamp(coord, 0, size - 1), LINEAR clamp(coord, -1, size) (border texels).
        return mag_linear ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    };
    k.u = addr(t.wrap_s);
    k.v = addr(t.wrap_t);
    if (mipmapped(m)) {
        k.mip = (m == GL_NEAREST_MIPMAP_LINEAR || m == GL_LINEAR_MIPMAP_LINEAR) ? 1 : 0;
        // Levels base..q (3.9.7): q = MAX_LEVEL (the image holds no more than its levels).
        const std::uint32_t last = t.img.levels ? t.img.levels - 1 : 0;
        float q = float(t.max_level < 0 ? 0 : std::uint32_t(t.max_level) < last ? t.max_level : GLint(last));
        k.min_lod = t.min_lod;
        k.max_lod = t.max_lod < q ? t.max_lod : q;
        if (k.max_lod < k.min_lod) k.max_lod = k.min_lod;
    } else {
        // Base level only: the usual Vulkan equivalent of a non-mipmapped minification filter.
        k.mip = 0;
        k.min_lod = 0.f;
        k.max_lod = 0.25f;
    }
    const float lim = vk::core.props.limits.maxSamplerLodBias;
    k.bias = t.lod_bias > lim ? lim : t.lod_bias < -lim ? -lim : t.lod_bias;
    for (const SamplerEntry& e : g_samplers)
        if (std::memcmp(&e.key, &k, sizeof k) == 0) return e.sampler;
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = k.mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = k.min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = k.mip ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = VkSamplerAddressMode(k.u);
    si.addressModeV = VkSamplerAddressMode(k.v);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    si.mipLodBias = k.bias;
    si.minLod = k.min_lod;
    si.maxLod = k.max_lod;
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;  // GL's initial TEXTURE_BORDER_COLOR (0, 0, 0, 0)
    VkSampler s = VK_NULL_HANDLE;
    if (vk::vkd.vkCreateSampler(vk::core.device, &si, nullptr, &s) != VK_SUCCESS) {
        ORIONVK_LOGE("vkCreateSampler failed");
        return VK_NULL_HANDLE;
    }
    g_samplers.push_back({k, s});
    return s;
}

[[gnu::noinline]] bool init_white() {
    if (g_white.image) return true;
    if (!create_image(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, false, g_white)) return false;
    const VkCommandBuffer up = egl::g.ring.upload_cmd();
    image_barrier(up, g_white.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue white{};
    white.float32[0] = white.float32[1] = white.float32[2] = white.float32[3] = 1.f;
    const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::vkd.vkCmdClearColorImage(up, g_white.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &r);
    image_barrier(up, g_white.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    return vk::vkd.vkCreateSampler(vk::core.device, &si, nullptr, &g_white_sampler) == VK_SUCCESS;
}

void destroy_image_now(Image& img) {
    if (img.view) vk::vkd.vkDestroyImageView(vk::core.device, img.view, nullptr);
    if (img.image) vmaDestroyImage(vk::core.vma, img.image, img.mem);
    img = Image{};
}

// ---- uploads ---------------------------------------------------------------------------------------------
// Staging for `size` bytes (D81): the frame arena below 1 MiB, else a dedicated buffer retired after the frame.
struct Staging {
    VkBuffer buffer;
    VkDeviceSize offset;
    std::uint8_t* ptr;
    VmaAllocation alloc;  // dedicated only (flushed after writing)
};

[[gnu::noinline]] bool staging(VkDeviceSize size, Staging& out) {
    if (size < kDedicatedStaging) {
        const vk::ArenaAlloc a = egl::g.ring.current().arena.alloc(size, 16);
        out = {a.buffer, a.offset, static_cast<std::uint8_t*>(a.ptr), VK_NULL_HANDLE};
        return a.ptr != nullptr;
    }
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    VkBuffer b = VK_NULL_HANDLE;
    VmaAllocation a = VK_NULL_HANDLE;
    if (vmaCreateBuffer(vk::core.vma, &bi, &ai, &b, &a, &info) != VK_SUCCESS || !info.pMappedData) {
        ORIONVK_LOGE("staging buffer of %llu bytes failed", static_cast<unsigned long long>(size));
        if (b) vmaDestroyBuffer(vk::core.vma, b, a);
        return false;
    }
    egl::g.ring.retire(b, a);
    ++g_staging_dedicated;
    out = {b, 0, static_cast<std::uint8_t*>(info.pMappedData), a};
    return true;
}

// Writes w x h pixels at (x, y) of `level` (the caller checked the region).
void upload(Texture& t, std::uint32_t level, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
            const void* pixels, GLenum format) {
    const VkDeviceSize size = VkDeviceSize(w) * h * 4;
    if (!size) return;
    Staging st{};
    if (!staging(size, st)) return;
    convert_pixels(static_cast<const std::uint8_t*>(pixels), std::size_t(w) * 4, format, st.ptr, std::size_t(w) * 4,
                   t.img.format, w, h);
    if (st.alloc) vmaFlushAllocation(vk::core.vma, st.alloc, 0, VK_WHOLE_SIZE);
    bool inl = false;
    const VkCommandBuffer cmd = texture_transfer_cmd(t, &inl);
    texture_to_dst(t, cmd, inl);
    VkBufferImageCopy r{};
    r.bufferOffset = st.offset;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
    r.imageOffset = {std::int32_t(x), std::int32_t(y), 0};
    r.imageExtent = {w, h, 1};
    vk::vkd.vkCmdCopyBufferToImage(cmd, st.buffer, t.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    if (inl) texture_inline_done(t, cmd);
}

// D77: a new image of `levels` levels for `t` (old levels below `keep` copied when keep > 0).
[[gnu::noinline]] bool new_image(Texture& t, VkFormat format, std::uint32_t w, std::uint32_t h, std::uint32_t levels,
                                 std::uint32_t keep) {
    Image ni{};
    if (!create_image(format, w, h, levels, false, ni)) return false;
    Image old = t.img;
    const bool old_pending = t.pending == g_batch;
    t.img = ni;
    t.used_serial = 0;  // the new image is not read by anything recorded so far (D72)
    t.pending = 0;
    if (keep && old.image) {
        const VkCommandBuffer up = egl::g.ring.upload_cmd();
        const VkImageLayout ol = old_pending ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        image_barrier(up, old.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, old.levels, ol, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        texture_to_dst(t, up, false);
        for (std::uint32_t l = 0; l < keep && l < old.levels; ++l) {
            if (!(t.defined & (1u << l))) continue;
            VkImageCopy c{};
            c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            c.extent = {(w >> l) ? (w >> l) : 1, (h >> l) ? (h >> l) : 1, 1};
            vk::vkd.vkCmdCopyImage(up, old.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        image_barrier(up, old.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, old.levels, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ol);
    }
    if (old.image) retire_image(old);
    t.sampler = VK_NULL_HANDLE;
    ++texture_generation;
    return true;
}

[[gnu::noinline]] void define_proxy(GLint level, GLsizei w, GLsizei h) {
    if (level < 0 || level >= GLint(kMaxLevels)) return;
    // D80: the largest DEVICE_LOCAL heap / 4 bounds one RGBA8 image.
    const VkPhysicalDeviceMemoryProperties* mp = nullptr;
    vmaGetMemoryProperties(vk::core.vma, &mp);
    VkDeviceSize heap = 0;
    for (std::uint32_t i = 0; i < mp->memoryHeapCount; ++i)
        if ((mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp->memoryHeaps[i].size > heap)
            heap = mp->memoryHeaps[i].size;
    const std::uint32_t lim = vk::core.props.limits.maxImageDimension2D;
    const bool ok = w > 0 && h > 0 && std::uint32_t(w) <= lim && std::uint32_t(h) <= lim &&
                    VkDeviceSize(w) * VkDeviceSize(h) * 4 <= heap / 4;
    g_proxy_w[level] = ok ? std::uint32_t(w) : 0;
    g_proxy_h[level] = ok ? std::uint32_t(h) : 0;
}

bool data_format_ok(GLenum format, GLenum type) {
    return (format == GL_RGBA || format == GL_BGRA) && (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_INT_8_8_8_8_REV);
}

Texture& bound(const State& s) { return object(s.unit[s.active_unit].texture); }

}  // namespace

// ---- shared helpers ------------------------------------------------------------------------------------------
Texture* texture_object(GLuint name) {
    return name < g_tex.size() && g_tex[name].used ? &g_tex[name] : nullptr;
}

bool texture_usable(GLuint name) { return name < g_tex.size() && g_tex[name].used && g_tex[name].complete; }

std::uint32_t texture_set_count() { return g_set_count; }
std::uint64_t staging_dedicated_count() { return g_staging_dedicated; }

void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, std::uint32_t level,
                   std::uint32_t levels, VkImageLayout from, VkImageLayout to) {
    // Conservative masks: every stage / access an OrionVK image can see on either side.
    constexpr VkPipelineStageFlags kStages = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    constexpr VkAccessFlags kAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                                      VK_ACCESS_TRANSFER_WRITE_BIT;
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : kAccess;
    b.dstAccessMask = kAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, level, levels, 0, 1};
    vk::vkd.vkCmdPipelineBarrier(cmd, from == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : kStages,
                                 kStages, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool create_image(VkFormat format, std::uint32_t w, std::uint32_t h, std::uint32_t levels, bool depth, Image& out) {
    out = Image{};
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {w, h, 1};
    ii.mipLevels = levels;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = depth ? VkImageUsageFlags(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                     : VkImageUsageFlags(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);  // D83
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(vk::core.vma, &ii, &ai, &out.image, &out.mem, nullptr) != VK_SUCCESS) {
        ORIONVK_LOGE("image %ux%u (%u levels) could not be created", w, h, levels);
        out = Image{};
        return false;
    }
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {aspect, 0, levels, 0, 1};
    if (vk::vkd.vkCreateImageView(vk::core.device, &vi, nullptr, &out.view) != VK_SUCCESS) {
        destroy_image_now(out);
        return false;
    }
    out.format = format;
    out.width = w;
    out.height = h;
    out.levels = levels;
    out.id = g_next_id++;
    image_barrier(egl::g.ring.upload_cmd(), out.image, aspect, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED,
                  depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}

void retire_image(Image& img) {
    if (!img.image) return;
    egl::g.ring.defer([](std::uint64_t image, std::uint64_t mem, std::uint64_t view) {
        vk::vkd.vkDestroyImageView(vk::core.device, vk::bits_handle<VkImageView>(view), nullptr);
        vmaDestroyImage(vk::core.vma, vk::bits_handle<VkImage>(image), vk::bits_handle<VmaAllocation>(mem));
    }, vk::handle_bits(img.image), vk::handle_bits(img.mem), vk::handle_bits(img.view));
    invalidate_sets();  // cached sets may name the view
    img = Image{};
}

VkFormat color_format(GLenum data_format) {
    if (data_format != GL_BGRA) return VK_FORMAT_R8G8B8A8_UNORM;
    if (g_bgra_ok < 0) [[unlikely]] {
        // D71: everything a texture can be used for (sampling, uploads / readbacks, blits, FBO rendering).
        constexpr VkFormatFeatureFlags kNeed =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
            VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
        VkFormatProperties fp{};
        vk::vkd.vkGetPhysicalDeviceFormatProperties(vk::core.gpu, VK_FORMAT_B8G8R8A8_UNORM, &fp);
        g_bgra_ok = !force_rgba_fallback && (fp.optimalTilingFeatures & kNeed) == kNeed;
        if (!g_bgra_ok) ORIONVK_LOGI("B8G8R8A8_UNORM textures unsupported: BGRA data stored as R8G8B8A8 (D71)");
    }
    return g_bgra_ok ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
}

void textures_init_formats() {
    g_bgra_ok = -1;
    (void)color_format(GL_BGRA);
}

void convert_pixels(const std::uint8_t* src, std::size_t src_stride, GLenum src_format, std::uint8_t* dst,
                    std::size_t dst_stride, VkFormat dst_format, std::uint32_t w, std::uint32_t h) {
    // Memory order: UNSIGNED_BYTE is the format's order; UNSIGNED_INT_8_8_8_8_REV puts the first component in
    // bits 0..7, i.e. the same byte order on a little-endian target.
    static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
    const bool src_bgra = src_format == GL_BGRA;
    const bool dst_bgra = dst_format == VK_FORMAT_B8G8R8A8_UNORM;
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint8_t* s = src + y * src_stride;
        std::uint8_t* d = dst + y * dst_stride;
        if (src_bgra == dst_bgra) {
            std::memcpy(d, s, std::size_t(w) * 4);
            continue;
        }
        for (std::uint32_t x = 0; x < w; ++x, s += 4, d += 4) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = s[3];
        }
    }
}

VkCommandBuffer texture_transfer_cmd(Texture& t, bool* inline_) {
    if (t.used_serial == egl::g.ring.serial()) {
        *inline_ = true;
        return frame_transfer_cmd();
    }
    *inline_ = false;
    return egl::g.ring.upload_cmd();
}

void texture_to_dst(Texture& t, VkCommandBuffer cmd, bool inline_) {
    if (inline_) {
        image_barrier(cmd, t.img.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, t.img.levels,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        return;
    }
    if (t.pending == g_batch) return;  // already waiting in TRANSFER_DST in this upload command buffer
    image_barrier(cmd, t.img.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, t.img.levels,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    t.pending = g_batch;
    g_pending.push_back({t.img.image, t.img.levels});
}

void texture_inline_done(Texture& t, VkCommandBuffer cmd) {
    image_barrier(cmd, t.img.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, t.img.levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void textures_before_submit() {
    if (g_pending.empty()) return;
    const VkCommandBuffer up = egl::g.ring.upload_cmd();
    for (const PendingImage& p : g_pending)
        image_barrier(up, p.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, p.levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_pending.clear();
    ++g_batch;
}

VkDescriptorSet texture_set(const State& s) {
    if (!g_white.image && !init_white()) [[unlikely]] return VK_NULL_HANDLE;
    const std::uint64_t serial = egl::g.ring.serial();
    SetEntry& k = g_probe;
    for (int u = 0; u < kUnits; ++u) {
        const GLuint name = s.unit[u].texture;
        Texture* t = (s.unit[u].enables & kUnitTexture2D) && name < g_tex.size() ? &g_tex[name] : nullptr;
        if (t && t->used && t->complete) {
            if (!t->sampler) [[unlikely]] t->sampler = make_sampler(*t);
            t->used_serial = serial;
            k.ids[u] = t->img.id;
            k.samplers[u] = t->sampler;
            g_views[u] = t->img.view;
        } else {
            k.ids[u] = 0;
            k.samplers[u] = g_white_sampler;
            g_views[u] = g_white.view;
        }
    }
    if (g_set_count * 2 >= g_sets.size()) [[unlikely]] grow_sets();
    const std::uint32_t mask = g_sets.size() - 1;
    std::uint32_t i = hash_set(k) & mask;
    for (;; i = (i + 1) & mask) {
        SetEntry& e = g_sets[i];
        if (!e.used) break;
        if (std::memcmp(e.ids, k.ids, sizeof k.ids) == 0 && std::memcmp(e.samplers, k.samplers, sizeof k.samplers) == 0)
            return e.set;
    }
    const VkDescriptorSet set = create_set(k, g_views);
    if (!set) {
        ORIONVK_LOGE("texture descriptor set allocation failed: draw dropped");
        return VK_NULL_HANDLE;
    }
    SetEntry& e = g_sets[i];
    std::memcpy(e.ids, k.ids, sizeof k.ids);
    std::memcpy(e.samplers, k.samplers, sizeof k.samplers);
    e.set = set;
    e.used = true;
    ++g_set_count;
    return set;
}

void textures_shutdown() {
    const VkDevice dev = vk::core.device;
    if (dev) {
        for (Texture& t : g_tex) destroy_image_now(t.img);
        destroy_image_now(g_white);
        for (VkDescriptorPool p : g_pools) vk::vkd.vkDestroyDescriptorPool(dev, p, nullptr);
        for (SamplerEntry& e : g_samplers) vk::vkd.vkDestroySampler(dev, e.sampler, nullptr);
        if (g_white_sampler) vk::vkd.vkDestroySampler(dev, g_white_sampler, nullptr);
    }
    g_white_sampler = VK_NULL_HANDLE;
    g_tex.reset();
    g_free.reset();
    g_pools.reset();
    g_pool_left = 0;
    g_sets.reset();
    g_set_count = 0;
    g_samplers.reset();
    g_pending.reset();
    g_batch = 1;
    g_bgra_ok = -1;
    std::memset(g_proxy_w, 0, sizeof g_proxy_w);
    std::memset(g_proxy_h, 0, sizeof g_proxy_h);
    ++texture_generation;
}

// ---- entry points ------------------------------------------------------------------------------------------
ORIONVK_GL_API void glGenTextures(GLsizei n, GLuint* textures) {
    ORIONVK_GL_CTX();
    if (g_tex.empty()) object(0);
    for (GLsizei i = 0; i < n; ++i) {
        GLuint name = 0;
        while (!g_free.empty()) {  // a freed name may have been re-created by glBindTexture meanwhile
            const GLuint f = g_free.back();
            g_free.pop_back();
            if (!g_tex[f].used) {
                name = f;
                break;
            }
        }
        if (!name) name = g_tex.size();
        object(name);
        textures[i] = name;
    }
}

ORIONVK_GL_API void glDeleteTextures(GLsizei n, const GLuint* textures) {
    State& s = ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = textures[i];
        if (name == 0 || name >= g_tex.size() || !g_tex[name].used) continue;  // ignored (3.9.13)
        Texture& t = g_tex[name];
        retire_image(t.img);
        t.used = false;
        t.complete = false;
        g_free.push_back(name);
        ++texture_generation;
        // 3.9.13: a deleted bound texture reverts the binding to 0; 4.4.2.3: detached from the bound framebuffer
        // (every framebuffer here, D36 shared objects).
        for (Unit& u : s.unit)
            if (u.texture == name) {
                u.texture = 0;
                s.dirty |= kDirtyTexture;
            }
        fbo_texture_deleted(s, name);
    }
}

ORIONVK_GL_API void glBindTexture(GLenum target, GLuint texture) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_2D) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    object(texture);
    set(s, s.unit[s.active_unit].texture, texture, kDirtyTexture);
}

ORIONVK_GL_API void glTexParameteri(GLenum target, GLenum pname, GLint param) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_2D) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Texture& t = bound(s);
    const GLenum p = GLenum(param);
    switch (pname) {
        case GL_TEXTURE_MIN_FILTER:
            if (p != GL_NEAREST && p != GL_LINEAR && p != GL_NEAREST_MIPMAP_LINEAR && p != GL_LINEAR_MIPMAP_LINEAR)
                return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
            if (t.min_filter == p) return;
            t.min_filter = p;
            break;
        case GL_TEXTURE_MAG_FILTER:
            if (p != GL_NEAREST && p != GL_LINEAR) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
            if (t.mag_filter == p) return;
            t.mag_filter = p;
            break;
        case GL_TEXTURE_WRAP_S:
        case GL_TEXTURE_WRAP_T: {
            if (p != GL_CLAMP && p != GL_REPEAT) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
            GLenum& w = pname == GL_TEXTURE_WRAP_S ? t.wrap_s : t.wrap_t;
            if (w == p) return;
            w = p;
            break;
        }
        case GL_TEXTURE_MIN_LOD:
            if (t.min_lod == float(param)) return;
            t.min_lod = float(param);
            break;
        case GL_TEXTURE_MAX_LOD:
            if (t.max_lod == float(param)) return;
            t.max_lod = float(param);
            break;
        case GL_TEXTURE_MAX_LEVEL:
            if (t.max_level == param) return;
            t.max_level = param;
            break;
        default: return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    }
    changed(t);
}

ORIONVK_GL_API void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_2D || pname != GL_TEXTURE_LOD_BIAS) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Texture& t = bound(s);
    if (t.lod_bias == param) return;
    t.lod_bias = param;
    changed(t);
}

ORIONVK_GL_API void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                                 GLint border, GLenum format, GLenum type, const void* pixels) {
    State& s = ORIONVK_GL_CTX();
    if ((target != GL_TEXTURE_2D && target != GL_PROXY_TEXTURE_2D) ||
        (GLenum(internalformat) != GL_RGBA && GLenum(internalformat) != GL_RGBA8) || !data_format_ok(format, type))
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    (void)border;  // 1.12.2 passes 0 (no border texels, D42: no range check)
    if (target == GL_PROXY_TEXTURE_2D) return define_proxy(level, width, height);
    if (level < 0 || level >= GLint(kMaxLevels) || width < 0 || height < 0) {
        log_once("glTexImage2D level / size out of range: ignored");
        return;
    }
    Texture& t = bound(s);
    const std::uint32_t w = std::uint32_t(width), h = std::uint32_t(height), l = std::uint32_t(level);
    if (l == 0) {
        if (!w || !h) {  // the null texture (3.9.1)
            retire_image(t.img);
            t.defined = 0;
            changed(t);
            return;
        }
        const VkFormat f = color_format(format);
        if (!(t.img.image && t.img.width == w && t.img.height == h && t.img.format == f)) {
            std::uint32_t levels = log2_floor(w > h ? w : h) + 1;
            const std::uint32_t ml = t.max_level < 0 ? 0 : std::uint32_t(t.max_level);
            if (ml + 1 < levels) levels = ml + 1;
            if (levels > kMaxLevels) levels = kMaxLevels;
            t.defined = 0;
            if (!new_image(t, f, w, h, levels, 0)) {
                changed(t);
                return;
            }
        }
        t.defined |= 1;
    } else {
        if (!t.img.image) {
            log_once("glTexImage2D of a level above 0 without level 0: ignored");
            return;
        }
        const std::uint32_t ew = (t.img.width >> l) ? (t.img.width >> l) : 1;
        const std::uint32_t eh = (t.img.height >> l) ? (t.img.height >> l) : 1;
        if (w != ew || h != eh || color_format(format) != t.img.format) {
            log_once("glTexImage2D level of inconsistent size / format: texture incomplete, data dropped");
            t.defined &= ~(1u << l);
            changed(t);
            return;
        }
        if (l >= t.img.levels &&
            !new_image(t, t.img.format, t.img.width, t.img.height, l + 1, t.img.levels)) {  // D77
            changed(t);
            return;
        }
        t.defined |= 1u << l;
    }
    changed(t);
    if (pixels) upload(t, l, 0, 0, w, h, pixels, format);
}

ORIONVK_GL_API void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
                                    GLsizei height, GLenum format, GLenum type, const void* pixels) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_TEXTURE_2D || format != GL_BGRA || type != GL_UNSIGNED_INT_8_8_8_8_REV)
        return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    Texture& t = bound(s);
    if (level < 0 || level >= GLint(kMaxLevels) || !(t.defined & (1u << level)) || xoffset < 0 || yoffset < 0 ||
        width < 0 || height < 0 || !pixels) {
        log_once("glTexSubImage2D outside the texture's images: ignored");
        return;
    }
    const std::uint32_t lw = (t.img.width >> level) ? (t.img.width >> level) : 1;
    const std::uint32_t lh = (t.img.height >> level) ? (t.img.height >> level) : 1;
    if (std::uint32_t(xoffset) + std::uint32_t(width) > lw || std::uint32_t(yoffset) + std::uint32_t(height) > lh) {
        log_once("glTexSubImage2D outside the texture's images: ignored");
        return;
    }
    upload(t, std::uint32_t(level), std::uint32_t(xoffset), std::uint32_t(yoffset), std::uint32_t(width),
           std::uint32_t(height), pixels, format);
}

ORIONVK_GL_API void glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint* params) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_PROXY_TEXTURE_2D || pname != GL_TEXTURE_WIDTH) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    *params = level >= 0 && level < GLint(kMaxLevels) ? GLint(g_proxy_w[level]) : 0;
}

}  // namespace orionvk::gl
