// S6 draw recording: geometry from S5 becomes Vulkan draws on the current draw surface's default framebuffer.
// One render pass per target per frame, begun lazily at the first draw or clear (D69: a clear before it becomes
// loadOp CLEAR); pipelines from the key cache (ff.cpp, D63); uniform blocks written only when their state is
// dirty (D62); dynamic viewport / scissor / line width / depth bias (D66); quads through shared index buffers
// (D53, D64); wide lines expanded in the vertex shader (D68); until S7 every texture unit samples a 1x1 white
// image (D60, D70).
#include <cstring>

#include "egl/egl.hpp"
#include "gl/entry.hpp"
#include "gl/ff.hpp"
#include "vk/upload.hpp"

namespace orionvk::gl {

bool capture_packets = false;

namespace {

constexpr std::uint32_t kStateBits = kDirtyEnable | kDirtyBlend | kDirtyDepth | kDirtyRaster | kDirtyAlpha |
                                     kDirtyShade | kDirtyFog | kDirtyLighting | kDirtyTexEnv | kDirtyTexGen;
constexpr std::uint32_t kXformBits = kDirtyProjection | kDirtyTexMatrix | kDirtyViewport | kDirtyRaster;
constexpr std::uint32_t kEnvBits = kDirtyLighting | kDirtyFog | kDirtyTexEnv | kDirtyTexGen;
constexpr std::uint32_t kPushBits = kDirtyModelview | kDirtyCurrent | kDirtyAlpha;
constexpr std::uint32_t kPendingColor = 1, kPendingDepth = 2;
constexpr std::uint32_t kSetsPerPool = 64;

// Per frame slot: descriptor sets of the UBO blocks (they name the arena chunk) and framebuffers, released
// when the slot is reused (its fence has signaled by then).
struct Slot {
    VkDescriptorPool pool;
    PodVec<VkFramebuffer> framebuffers;
};

struct Rec {
    std::uint64_t serial;  // frame these bindings belong to (0: none)
    const State* ctx;
    std::uint32_t force;   // dirty bits to treat as set (new frame / context / pass)
    bool in_pass;
    std::uint32_t pending;  // kPending* clears waiting for the pass to begin
    float clear_color[4];
    float clear_depth;
    // Target of the open pass.
    VkExtent2D physical;
    vk::Rotation rotation;
    std::uint32_t cls;
    float rot[4];
    // Bound state.
    PipelineKey kstate;    // state part of the key (key_state), valid unless `force & kStateBits`
    PipelineKey key;       // full key of the bound pipeline
    VkPipeline pipeline;
    bool lines_bound;      // the bound pipeline has a dynamic line width
    bool line_width_set;
    VkBuffer index_buffer;
    VkBuffer xf_buf, env_buf;
    std::uint32_t xf_off, env_off;
    VkDescriptorSet ubo_set;
    VkBuffer set_xf, set_env;  // buffers ubo_set describes
    bool ubo_bound, tex_bound, push_valid;
    float tex23[8];
};

Rec g_rec{};
Slot g_slots[vk::kFramesInFlight]{};
bool g_ready = false;

// White texture + its descriptor set (D60, D70).
VkImage g_white = VK_NULL_HANDLE;
VmaAllocation g_white_mem = VK_NULL_HANDLE;
VkImageView g_white_view = VK_NULL_HANDLE;
VkSampler g_sampler = VK_NULL_HANDLE;
VkDescriptorPool g_tex_pool = VK_NULL_HANDLE;
VkDescriptorSet g_tex_set = VK_NULL_HANDLE;

// Shared quad index buffers (D53): [0] 0,1,2, 0,2,3 (smooth), [1] 3,0,1, 3,1,2 (D64: FLAT, first vertex = 4i).
vk::StaticBuffer g_quad_ib[2]{};
std::uint32_t g_quad_cap = 0;  // quads

PodVec<DrawPacket> g_packets;
std::uint64_t g_packets_serial = 0;

// Draw scratch (one GL thread, D22): statics keep arrays off the stack (no stack-protector canary).
PipelineKey g_key;
PushBlock g_push;
VkBuffer g_vb[2 * kArrayCount];
VkDeviceSize g_vb_off[2 * kArrayCount];
std::uint32_t g_ubo_offs[2];

[[gnu::noinline]] bool grow_quads(std::uint32_t quads) {
    std::uint32_t cap = g_quad_cap ? g_quad_cap * 2 : 16384;
    while (cap < quads) cap *= 2;
    vk::FrameRing& ring = egl::g.ring;
    for (int pattern = 0; pattern < 2; ++pattern) {
        vk::StaticBuffer nb;
        const vk::StaticWrite w =
            vk::static_begin(ring, VkDeviceSize(cap) * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, nb);
        if (!w.ptr) return false;
        auto* idx = static_cast<std::uint32_t*>(w.ptr);
        constexpr std::uint32_t kPat[2][6] = {{0, 1, 2, 0, 2, 3}, {3, 0, 1, 3, 1, 2}};
        for (std::uint32_t q = 0; q < cap; ++q, idx += 6)
            for (int i = 0; i < 6; ++i) idx[i] = q * 4 + kPat[pattern][i];
        vk::static_end(ring, nb, w);
        if (g_quad_ib[pattern].buffer) ring.retire(g_quad_ib[pattern].buffer, g_quad_ib[pattern].alloc);
        g_quad_ib[pattern] = nb;
    }
    g_quad_cap = cap;
    return true;
}

[[maybe_unused]] void log_once([[maybe_unused]] const char* what) {
#if ORIONVK_VK_DEBUG
    static const char* logged[8];
    static int n = 0;
    for (int i = 0; i < n; ++i)
        if (logged[i] == what) return;
    if (n < 8) logged[n++] = what;
    ORIONVK_LOGW("%s", what);
#endif
}

// ---- one-time objects -----------------------------------------------------------------------------------
[[gnu::noinline]] bool init_slow() {
    if (!ff_init()) return false;
    const VkDevice dev = vk::core.device;
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * kSetsPerPool};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = kSetsPerPool;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    for (Slot& sl : g_slots)
        if (vk::vkd.vkCreateDescriptorPool(dev, &pi, nullptr, &sl.pool) != VK_SUCCESS) return false;
    // White 1x1 texture, cleared in the frame's upload command buffer.
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {1, 1, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(vk::core.vma, &ii, &ai, &g_white, &g_white_mem, nullptr) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = g_white;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk::vkd.vkCreateImageView(dev, &vi, nullptr, &g_white_view) != VK_SUCCESS) return false;
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (vk::vkd.vkCreateSampler(dev, &si, nullptr, &g_sampler) != VK_SUCCESS) return false;
    VkCommandBuffer up = egl::g.ring.upload_cmd();
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g_white;
    b.subresourceRange = vi.subresourceRange;
    vk::vkd.vkCmdPipelineBarrier(up, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
    VkClearColorValue white{};
    white.float32[0] = white.float32[1] = white.float32[2] = white.float32[3] = 1.f;
    vk::vkd.vkCmdClearColorImage(up, g_white, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &b.subresourceRange);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vk::vkd.vkCmdPipelineBarrier(up, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &b);
    // Texture set (D70): one set per (view, sampler) tuple; S6 has only the white one.
    VkDescriptorPoolSize ts{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kUnits};
    pi.maxSets = 1;
    pi.pPoolSizes = &ts;
    if (vk::vkd.vkCreateDescriptorPool(dev, &pi, nullptr, &g_tex_pool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo da{};
    da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    da.descriptorPool = g_tex_pool;
    da.descriptorSetCount = 1;
    da.pSetLayouts = &ff.tex_layout;
    if (vk::vkd.vkAllocateDescriptorSets(dev, &da, &g_tex_set) != VK_SUCCESS) return false;
    VkDescriptorImageInfo img[kUnits];
    for (VkDescriptorImageInfo& i : img) i = {g_sampler, g_white_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = g_tex_set;
    w.descriptorCount = kUnits;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = img;
    vk::vkd.vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    g_ready = true;
    return true;
}

bool ready() {
    if (g_ready) [[likely]] return true;
    static bool failed = false;
    if (failed) return false;
    if (init_slow()) return true;
    ORIONVK_LOGE("fixed-function draw objects could not be created: draws are dropped");
    failed = true;
    return false;
}

// ---- frame / pass ---------------------------------------------------------------------------------------
[[gnu::noinline]] void new_frame(std::uint64_t serial) {
    Slot& sl = g_slots[egl::g.ring.index()];
    vk::vkd.vkResetDescriptorPool(vk::core.device, sl.pool, 0);
    for (VkFramebuffer f : sl.framebuffers) vk::vkd.vkDestroyFramebuffer(vk::core.device, f, nullptr);
    sl.framebuffers.clear();
    Rec& r = g_rec;
    r = Rec{};
    r.serial = serial;
    r.force = ~0u;
}

// The current frame's recorder, set up for it. False: nothing can be recorded (no frame / init failed).
bool sync_frame() {
    if (!egl::g.frame_open || !ready()) [[unlikely]] return false;
    const std::uint64_t serial = egl::g.ring.serial();
    if (g_rec.serial != serial) [[unlikely]] new_frame(serial);
    return true;
}

[[gnu::noinline]] bool begin_pass() {
    Rec& r = g_rec;
    egl::DefaultTarget t{};
    if (!egl::default_target(egl::g.draw, t)) return false;
    const std::uint32_t cls = pass_class(t.format, vk::core.depth_format);
    if (cls == kMaxPassClasses) return false;
    const VkCommandBuffer cmd = egl::g.ring.current().cmd;
    VkAttachmentLoadOp color_load = VK_ATTACHMENT_LOAD_OP_LOAD;
    if (r.pending & kPendingColor) color_load = VK_ATTACHMENT_LOAD_OP_CLEAR;
    else if (*t.layout == VK_IMAGE_LAYOUT_UNDEFINED) color_load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // no contents yet
    if (color_load == VK_ATTACHMENT_LOAD_OP_LOAD && *t.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        VkImageMemoryBarrier b{};  // e.g. after a transfer read-back
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.oldLayout = *t.layout;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk::vkd.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    const VkAttachmentLoadOp depth_load =
        (r.pending & kPendingDepth) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    const VkRenderPass rp = render_pass(cls, color_load, depth_load);
    if (!rp) return false;
    const VkImageView views[2] = {t.view, t.depth->view};
    VkFramebufferCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = rp;
    fi.attachmentCount = 2;
    fi.pAttachments = views;
    fi.width = t.physical.width;
    fi.height = t.physical.height;
    fi.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vk::vkd.vkCreateFramebuffer(vk::core.device, &fi, nullptr, &fb) != VK_SUCCESS) return false;
    g_slots[egl::g.ring.index()].framebuffers.push_back(fb);
    VkClearValue cv[2]{};
    std::memcpy(cv[0].color.float32, r.clear_color, 16);
    cv[1].depthStencil.depth = r.clear_depth;
    VkRenderPassBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = rp;
    bi.framebuffer = fb;
    bi.renderArea.extent = t.physical;
    bi.clearValueCount = 2;
    bi.pClearValues = cv;
    vk::vkd.vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    *t.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkRect2D scissor{{0, 0}, t.physical};  // no scissor entry point: the test is always disabled
    vk::vkd.vkCmdSetScissor(cmd, 0, 1, &scissor);
    r.in_pass = true;
    r.pending = 0;
    r.physical = t.physical;
    r.rotation = t.rotation;
    r.cls = cls;
    const vk::ClipRotation cr = vk::clip_rotation(t.rotation);
    std::memcpy(r.rot, cr.m, sizeof r.rot);
    r.force |= kDirtyViewport | kXformBits;  // viewport and the Xform block depend on the target
    return true;
}

// glViewport -> physical viewport (y flipped: GL's origin is the bottom-left corner, 2.12.1). False: empty.
[[gnu::noinline]] bool set_viewport(const State& s) {
    const Rec& r = g_rec;
    const GLint* v = s.viewport;
    if (v[2] <= 0 || v[3] <= 0) return false;
    const std::uint32_t lh = vk::swaps_axes(r.rotation) ? r.physical.width : r.physical.height;
    const vk::Rect l{v[0], std::int32_t(lh) - v[1] - v[3], std::uint32_t(v[2]), std::uint32_t(v[3])};
    const vk::Rect p = vk::to_physical(r.rotation, l, r.physical);
    const VkViewport vp{float(p.x), float(p.y), float(p.w), float(p.h), 0.f, 1.f};
    vk::vkd.vkCmdSetViewport(egl::g.ring.current().cmd, 0, 1, &vp);
    return true;
}

[[gnu::noinline]] VkDescriptorSet ubo_set(VkBuffer xf, VkBuffer env) {
    VkDescriptorSetAllocateInfo da{};
    da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    da.descriptorPool = g_slots[egl::g.ring.index()].pool;
    da.descriptorSetCount = 1;
    da.pSetLayouts = &ff.ubo_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vk::vkd.vkAllocateDescriptorSets(vk::core.device, &da, &set) != VK_SUCCESS) {
        ORIONVK_LOGE("uniform descriptor pool exhausted: draw dropped");
        return VK_NULL_HANDLE;
    }
    const VkDescriptorBufferInfo bi[2] = {{xf, 0, sizeof(XformBlock)}, {env, 0, sizeof(EnvBlock)}};
    VkWriteDescriptorSet w[2]{};
    for (std::uint32_t i = 0; i < 2; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[i].pBufferInfo = &bi[i];
    }
    vk::vkd.vkUpdateDescriptorSets(vk::core.device, 2, w, 0, nullptr);
    return set;
}

bool wide_needed(const State& s, GLenum mode) {
    if (mode != GL_LINES && mode != GL_LINE_STRIP) return false;
    const float w = float(int(s.raster.line_width + 0.5f));  // 3.5.2: rounded, at least 1
    if (w <= 1.f) return false;
    return !vk::core.features.wide_lines || force_no_wide_lines || w > vk::core.props.limits.lineWidthRange[1];
}

[[gnu::noinline]] void clear_quad(std::uint32_t mask, const float color[4]) {
    Rec& r = g_rec;
    const VkPipeline p = clear_pipeline(r.cls, mask);
    if (!p) return;
    const VkCommandBuffer cmd = egl::g.ring.current().cmd;
    vk::vkd.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    const VkViewport vp{0.f, 0.f, float(r.physical.width), float(r.physical.height), 0.f, 1.f};
    vk::vkd.vkCmdSetViewport(cmd, 0, 1, &vp);  // glClear ignores the viewport
    vk::vkd.vkCmdPushConstants(cmd, ff.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, color);
    vk::vkd.vkCmdDraw(cmd, 3, 1, 0, 0);
    r.pipeline = VK_NULL_HANDLE;  // the next draw rebinds its pipeline, viewport and push constants
    std::memset(&r.key, 0, sizeof r.key);
    r.push_valid = false;
    r.force |= kDirtyViewport;
}

// Test hook (capture_packets): out of line, so the ~500-byte packet never sits in emit's frame.
[[gnu::noinline]] void capture_packet(const State& s, const Geometry& g, VkBuffer ib, std::uint32_t index_count) {
    const Rec& r = g_rec;
    const std::uint64_t serial = egl::g.ring.serial();
    if (g_packets_serial != serial) {
        g_packets.clear();
        g_packets_serial = serial;
    }
    DrawPacket& p = *g_packets.append(1);
    std::memset(&p, 0, sizeof p);
    p.geo = g;
    p.index_buffer = ib;
    p.index_count = index_count;
    std::memcpy(p.color, s.color, sizeof p.color);
    std::memcpy(p.normal, s.normal, sizeof p.normal);
    for (int u = 0; u < kUnits; ++u) std::memcpy(p.texcoord[u], s.unit[u].texcoord, sizeof p.texcoord[u]);
    p.modelview = modelview_top(s);
    p.xform = r.xf_buf;
    p.xform_offset = r.xf_off;
    p.pipeline = r.pipeline;
    p.dirty = s.dirty;
}

}  // namespace

const PodVec<DrawPacket>& frame_packets() {
    if (g_packets_serial != egl::g.ring.serial()) g_packets.clear();
    return g_packets;
}

void emit(State& s, const Geometry& g) {
    if (!sync_frame()) [[unlikely]] return;
    Rec& r = g_rec;
    if (r.ctx != &s) [[unlikely]] {
        r.ctx = &s;
        r.force = ~0u;
    }
    if (!r.in_pass && !begin_pass()) [[unlikely]] return;
    const std::uint32_t d = s.dirty | r.force;
    const VkCommandBuffer cmd = egl::g.ring.current().cmd;
    if (d & kDirtyViewport) {
        if (!set_viewport(s)) return;  // empty viewport: nothing is drawn; the bits stay dirty
    }
    // Index buffer (checked before any state is consumed: a failure leaves everything dirty).
    VkBuffer ib = VK_NULL_HANDLE;
    std::uint32_t index_count = 0;
    if (g.mode == GL_QUADS) {
        const std::uint32_t quads = g.count / 4;
        if (quads > g_quad_cap && !grow_quads(quads)) [[unlikely]] return;
        ib = g_quad_ib[s.raster.shade_model == GL_FLAT ? 1 : 0].buffer;
        index_count = quads * 6;
    }
    // Pipeline.
    if (d & kStateBits) key_state(s, r.kstate);
    PipelineKey& k = g_key;
    std::memcpy(&k, &r.kstate, sizeof k);
    const bool wide = wide_needed(s, g.mode);
    if (!key_geometry(s, g, wide, k)) return;
    k.misc |= r.cls << kMiscPassShift;
    if ((s.enables & (1u << kCapColorLogicOp)) && (!vk::core.features.logic_op || force_no_logic_op)) [[unlikely]]
        key_logic_emulation(s, k);
    if (std::memcmp(&k, &r.key, sizeof k) != 0 || !r.pipeline) {
        const VkPipeline p = ff_pipeline(k);
        if (!p) return;
        if (p != r.pipeline) vk::vkd.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        r.pipeline = p;
        std::memcpy(&r.key, &k, sizeof k);
        const auto topo = (k.misc >> kMiscTopologyShift) & 7;
        r.lines_bound = !wide && topo <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    }
#if ORIONVK_VK_DEBUG
    if ((k.fs & kFsFlat) && (k.vs & kVsHasColor) && g.mode != GL_QUADS && !wide)
        log_once("FLAT with per-vertex colors on lines / strips / fans: Vulkan's first-vertex rule (D64)");
#endif
    // Uniform blocks (D62).
    vk::FrameArena& arena = egl::g.ring.current().arena;
    const VkDeviceSize ua = vk::core.props.limits.minUniformBufferOffsetAlignment;
    bool rebind = !r.ubo_bound;
    if ((d & kXformBits) || std::memcmp(r.tex23, s.unit[2].texcoord, 16) != 0 ||
        std::memcmp(r.tex23 + 4, s.unit[3].texcoord, 16) != 0) {
        const vk::ArenaAlloc a = arena.alloc(sizeof(XformBlock), ua);
        write_xform(s, r.rot, *static_cast<XformBlock*>(a.ptr));
        std::memcpy(r.tex23, s.unit[2].texcoord, 16);
        std::memcpy(r.tex23 + 4, s.unit[3].texcoord, 16);
        r.xf_buf = a.buffer;
        r.xf_off = std::uint32_t(a.offset);
        rebind = true;
    }
    if (d & kEnvBits) {
        const vk::ArenaAlloc a = arena.alloc(sizeof(EnvBlock), ua);
        write_env(s, *static_cast<EnvBlock*>(a.ptr));
        r.env_buf = a.buffer;
        r.env_off = std::uint32_t(a.offset);
        rebind = true;
    }
    if (rebind) {
        if (r.xf_buf != r.set_xf || r.env_buf != r.set_env || !r.ubo_set) {
            r.ubo_set = ubo_set(r.xf_buf, r.env_buf);
            r.set_xf = r.xf_buf;
            r.set_env = r.env_buf;
            if (!r.ubo_set) return;
        }
        g_ubo_offs[0] = r.xf_off;
        g_ubo_offs[1] = r.env_off;
        vk::vkd.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ff.layout, 0, 1, &r.ubo_set, 2,
                                        g_ubo_offs);
        r.ubo_bound = true;
    }
    if (!r.tex_bound) {
        vk::vkd.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ff.layout, 1, 1, &g_tex_set, 0, nullptr);
        r.tex_bound = true;
    }
    if ((d & kPushBits) || !r.push_valid) {
        write_push(s, g_push);
        vk::vkd.vkCmdPushConstants(cmd, ff.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                   sizeof g_push, &g_push);
        r.push_valid = true;
    }
    // Dynamic state (D66).
    if (d & kDirtyRaster) {
        // glPolygonOffset: o = m * factor + r * units (3.6.5, eq. 3.11) = slope * factor + constant * units in Vulkan.
        vk::vkd.vkCmdSetDepthBias(cmd, s.raster.offset_units, 0.f, s.raster.offset_factor);
        r.line_width_set = false;
    }
    if (r.lines_bound && !r.line_width_set) {
        const float w = float(int(s.raster.line_width + 0.5f));
        vk::vkd.vkCmdSetLineWidth(cmd, w < 1.f ? 1.f : w);
        r.line_width_set = true;
    }
    // Vertex buffers + draw.
    const std::uint32_t n = g.n_bindings;
    for (std::uint32_t i = 0; i < n; ++i) {
        g_vb[i] = g.bind[i].buffer;
        g_vb_off[i] = g.bind[i].offset;
    }
    if (wide) {  // D68: endpoint B = the same bindings one vertex later
        for (std::uint32_t i = 0; i < n; ++i) {
            g_vb[n + i] = g.bind[i].buffer;
            g_vb_off[n + i] = g.bind[i].offset + g.bind[i].stride;
        }
        vk::vkd.vkCmdBindVertexBuffers(cmd, 0, 2 * n, g_vb, g_vb_off);
        const std::uint32_t segments = g.mode == GL_LINES ? g.count / 2 : g.count - 1;
        vk::vkd.vkCmdDraw(cmd, 6, segments, 0, 0);
    } else {
        vk::vkd.vkCmdBindVertexBuffers(cmd, 0, n, g_vb, g_vb_off);
        if (ib) {
            if (ib != r.index_buffer) {
                vk::vkd.vkCmdBindIndexBuffer(cmd, ib, 0, VK_INDEX_TYPE_UINT32);
                r.index_buffer = ib;
            }
            vk::vkd.vkCmdDrawIndexed(cmd, index_count, 1, 0, 0, 0);
        } else {
            vk::vkd.vkCmdDraw(cmd, g.count, 1, 0, 0);
        }
    }
    if (capture_packets) [[unlikely]] capture_packet(s, g, ib, index_count);
    s.dirty = 0;
    r.force = 0;
}

void end_pass() {
    Rec& r = g_rec;
    if (!r.in_pass || r.serial != egl::g.ring.serial()) return;
    vk::vkd.vkCmdEndRenderPass(egl::g.ring.current().cmd);
    r.in_pass = false;
}

void frame_end() {
    Rec& r = g_rec;
    if (!g_ready || r.serial != egl::g.ring.serial() || !egl::g.frame_open) return;
    if (r.pending && !r.in_pass) begin_pass();  // a clear with nothing drawn after it
    end_pass();
}

void draw_shutdown() {
    const VkDevice dev = vk::core.device;
    if (dev) {
        for (Slot& sl : g_slots) {
            for (VkFramebuffer f : sl.framebuffers) vk::vkd.vkDestroyFramebuffer(dev, f, nullptr);
            sl.framebuffers.reset();
            if (sl.pool) vk::vkd.vkDestroyDescriptorPool(dev, sl.pool, nullptr);
            sl.pool = VK_NULL_HANDLE;
        }
        if (g_tex_pool) vk::vkd.vkDestroyDescriptorPool(dev, g_tex_pool, nullptr);
        if (g_sampler) vk::vkd.vkDestroySampler(dev, g_sampler, nullptr);
        if (g_white_view) vk::vkd.vkDestroyImageView(dev, g_white_view, nullptr);
        if (g_white) vmaDestroyImage(vk::core.vma, g_white, g_white_mem);
        for (vk::StaticBuffer& b : g_quad_ib) vk::static_destroy(b);
        ff_shutdown();
    }
    g_tex_pool = VK_NULL_HANDLE;
    g_tex_set = VK_NULL_HANDLE;
    g_sampler = VK_NULL_HANDLE;
    g_white_view = VK_NULL_HANDLE;
    g_white = VK_NULL_HANDLE;
    g_white_mem = VK_NULL_HANDLE;
    g_quad_cap = 0;
    g_ready = false;
    g_rec = Rec{};
    g_packets.reset();
    g_packets_serial = 0;
}

// ---- glClear (glspec30 4.2.3; D69) --------------------------------------------------------------------------
ORIONVK_GL_API void glClear(GLbitfield mask) {
    State& s = ORIONVK_GL_CTX();
    // Only the color and depth buffers exist (no stencil / accumulation buffer, D38): other bits clear nothing.
    // The color write mask and depth mask apply; the scissor test is never enabled (no entry point).
    const std::uint32_t cmask = s.raster.color_mask;
    const bool color = (mask & GL_COLOR_BUFFER_BIT) && cmask;
    const bool depth = (mask & GL_DEPTH_BUFFER_BIT) && s.raster.depth_mask;
    if ((!color && !depth) || !sync_frame()) return;
    Rec& r = g_rec;
    const float* c = s.clear_color;
    const bool quad = color && cmask != 0xF;
    if (!r.in_pass) {
        if (color && !quad) {
            r.pending |= kPendingColor;
            std::memcpy(r.clear_color, c, sizeof r.clear_color);
        }
        if (depth) {
            r.pending |= kPendingDepth;
            r.clear_depth = float(s.clear_depth);
        }
        if (quad && begin_pass()) clear_quad(cmask, c);
        return;
    }
    VkClearAttachment at[2]{};
    std::uint32_t n = 0;
    if (color && !quad) {
        at[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        at[n].colorAttachment = 0;
        std::memcpy(at[n].clearValue.color.float32, c, 16);
        ++n;
    }
    if (depth) {
        at[n].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        at[n].clearValue.depthStencil.depth = float(s.clear_depth);
        ++n;
    }
    if (n) {
        const VkClearRect rect{{{0, 0}, r.physical}, 0, 1};
        vk::vkd.vkCmdClearAttachments(egl::g.ring.current().cmd, n, at, 1, &rect);
    }
    if (quad) clear_quad(cmask, c);
}

}  // namespace orionvk::gl
