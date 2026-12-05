// S6 fixed-function emulation: keys, pipelines, uniform blocks (ff.hpp). The meaning of every field follows
// glspec30: 2.12 transforms, 2.19 lighting, 3.5 lines, 3.9 texture environments, 3.11 fog, 4.1 per-fragment
// operations.
#include "gl/ff.hpp"

#include <cstring>

#include "core/podvec.hpp"
#include "ff_spirv.inc"
#include "gl/entry.hpp"
#include "gl/texture.hpp"
#include "vk/core.hpp"

namespace orionvk::gl {

FfObjects ff{};
bool force_no_logic_op = false;
bool force_no_wide_lines = false;

namespace {

// ---- render pass classes ------------------------------------------------------------------------
struct PassClass {
    VkFormat color, depth;
    VkRenderPass rp[2][2][3][3];  // [offscreen][depth store][color load][depth load] (VkAttachmentLoadOp 0..2)
};
PassClass g_classes[kMaxPassClasses];
std::uint32_t g_n_classes = 0;

VkRenderPass create_render_pass(const PassClass& c, bool offscreen, bool depth_store, VkAttachmentLoadOp color_load,
                                VkAttachmentLoadOp depth_load) {
    const VkImageLayout color_rest =
        offscreen ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const bool has_depth = c.depth != VK_FORMAT_UNDEFINED;
    VkAttachmentDescription a[2]{};
    a[0].format = c.color;
    a[0].samples = VK_SAMPLE_COUNT_1_BIT;
    a[0].loadOp = color_load;
    a[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout = color_load == VK_ATTACHMENT_LOAD_OP_LOAD ? color_rest : VK_IMAGE_LAYOUT_UNDEFINED;
    a[0].finalLayout = color_rest;
    // D28: the default depth is transient; it is never stored, so every pass starts it cleared or undefined.
    // D74: an FBO depth renderbuffer is stored once its framebuffer needed it.
    a[1].format = c.depth;
    a[1].samples = VK_SAMPLE_COUNT_1_BIT;
    a[1].loadOp = depth_load;
    a[1].storeOp = offscreen && depth_store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[1].initialLayout = offscreen && depth_load == VK_ATTACHMENT_LOAD_OP_LOAD
                             ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                             : VK_IMAGE_LAYOUT_UNDEFINED;
    a[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    const VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference dref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &cref;
    sp.pDepthStencilAttachment = has_depth ? &dref : nullptr;
    // In: earlier passes on the same attachments, the swapchain acquire wait (issued at color output), texture
    // reads / transfers of an FBO color image. Out: later sampling / transfers of what this pass wrote.
    constexpr VkPipelineStageFlags kOther = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    constexpr VkPipelineStageFlags kAttach = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags kAttachAccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = kAttach | kOther;
    dep[0].dstStageMask = kAttach;
    dep[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_TRANSFER_WRITE_BIT;
    dep[0].dstAccessMask = kAttachAccess;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = kAttach;
    dep[1].dstStageMask = kAttach | kOther;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = kAttachAccess | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                           VK_ACCESS_TRANSFER_WRITE_BIT;
    VkRenderPassCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ci.attachmentCount = has_depth ? 2 : 1;
    ci.pAttachments = a;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    ci.dependencyCount = 2;
    ci.pDependencies = dep;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (vk::vkd.vkCreateRenderPass(vk::core.device, &ci, nullptr, &rp) != VK_SUCCESS) ORIONVK_LOGE("vkCreateRenderPass failed");
    return rp;
}

// ---- pipeline table (open addressing, D63) -------------------------------------------------------
struct Entry {
    PipelineKey key;
    VkPipeline pipeline;
    bool used;
};
PodVec<Entry> g_table;  // size = power of two
std::uint32_t g_count = 0;
VkPipeline g_clear[kMaxPassClasses][16];

std::uint32_t hash_key(const PipelineKey& k) {
    const auto* w = reinterpret_cast<const std::uint32_t*>(&k);
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < sizeof k / 4; ++i) {
        h ^= w[i];
        h *= 16777619u;
        h ^= h >> 15;
    }
    return h;
}

VkShaderModule make_module(const std::uint32_t* code, std::size_t bytes) {
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vk::vkd.vkCreateShaderModule(vk::core.device, &ci, nullptr, &m);
    return m;
}

const void* g_seed = nullptr;
std::size_t g_seed_size = 0;

[[gnu::noinline]] VkPipeline create_pipeline(const PipelineKey& k) {
    const bool wide = k.misc & kMiscWide;
    const auto topology = VkPrimitiveTopology((k.misc >> kMiscTopologyShift) & 7);
    // Specialization constants 0..6 = vs, tex, fs, env[4] (contiguous in the key).
    VkSpecializationMapEntry me[7];
    for (std::uint32_t i = 0; i < 7; ++i) me[i] = {i, i * 4, 4};
    VkSpecializationInfo si{7, me, 7 * 4, &k.vs};
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = wide ? ff.wide : ff.vert;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = ff.frag;
    st[0].pName = st[1].pName = "main";
    st[0].pSpecializationInfo = st[1].pSpecializationInfo = &si;

    // Vertex input. Wide lines (D68): bindings n..2n-1 repeat 0..n-1 (endpoint B, bound one vertex later),
    // every binding advances per instance by one segment.
    const std::uint32_t n = k.vi.n_bindings;
    const std::uint32_t step = topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ? 2 : 1;
    VkVertexInputBindingDescription b[2 * kArrayCount];
    VkVertexInputAttributeDescription a[2 * kArrayCount];
    std::uint32_t nb = 0, na = 0;
    for (std::uint32_t r = 0; r < (wide ? 2u : 1u); ++r) {
        for (std::uint32_t i = 0; i < n; ++i)
            b[nb++] = {r * n + i, std::uint32_t(k.vi.stride[i]) * (wide ? step : 1),
                       wide ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        for (std::uint32_t loc = 0; loc < kArrayCount; ++loc) {
            const VertexInputKey::Attr& at = k.vi.attr[loc];
            const bool dummy = at.format == VK_FORMAT_R8_UNORM && at.binding == 0 && at.offset == 0;
            a[na++] = {r * kArrayCount + loc, dummy ? 0u : r * n + at.binding, VkFormat(at.format), at.offset};
        }
    }
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = nb;
    vi.pVertexBindingDescriptions = b;
    vi.vertexAttributeDescriptionCount = na;
    vi.pVertexAttributeDescriptions = a;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = wide ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : topology;
    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = (k.misc >> kMiscCullShift) & 3;
    // GL's front face is CCW in window coordinates (y up). On the default framebuffer the y flip in the projection
    // (write_xform) mirrors y once more, so the winding Vulkan sees is CCW too; offscreen targets are not flipped
    // (D73), so GL's CCW is Vulkan's CW there.
    rs.frontFace = (k.misc & kMiscFrontCW) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.depthBiasEnable = (k.misc & kMiscDepthBias) ? VK_TRUE : VK_FALSE;
    rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = (k.misc & kMiscDepthTest) ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = (k.misc & kMiscDepthWrite) ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = VkCompareOp((k.misc >> kMiscDepthFuncShift) & 7);
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = (k.blend & 1) ? VK_TRUE : VK_FALSE;
    ba.srcColorBlendFactor = VkBlendFactor((k.blend >> 1) & 31);
    ba.dstColorBlendFactor = VkBlendFactor((k.blend >> 6) & 31);
    ba.srcAlphaBlendFactor = VkBlendFactor((k.blend >> 11) & 31);
    ba.dstAlphaBlendFactor = VkBlendFactor((k.blend >> 16) & 31);
    ba.colorBlendOp = ba.alphaBlendOp = VkBlendOp((k.blend >> 21) & 7);
    ba.colorWriteMask = (k.misc >> kMiscColorMaskShift) & 15;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.logicOpEnable = (k.misc & kMiscLogicOp) ? VK_TRUE : VK_FALSE;
    cb.logicOp = VkLogicOp((k.misc >> kMiscLogicOpShift) & 15);
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    for (int c = 0; c < 4; ++c) cb.blendConstants[c] = float((k.blend_const >> (8 * c)) & 255) / 255.f;
    const bool line = !wide && (topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                  VK_DYNAMIC_STATE_LINE_WIDTH};
    VkPipelineDynamicStateCreateInfo dy{};
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = line ? 4 : 3;  // D66: line width only where lines are rasterized
    dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = ff.layout;
    ci.renderPass = render_pass((k.misc >> kMiscPassShift) & 15, false, false, VK_ATTACHMENT_LOAD_OP_LOAD,
                                VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult r = vk::vkd.vkCreateGraphicsPipelines(vk::core.device, ff.cache, 1, &ci, nullptr, &p);
    if (r != VK_SUCCESS) {
        static bool logged = false;
        if (!logged) ORIONVK_LOGE("vkCreateGraphicsPipelines failed: %d", r);
        logged = true;
        return VK_NULL_HANDLE;
    }
    return p;
}

[[gnu::noinline]] void grow_table() {
    PodVec<Entry> old;
    const std::uint32_t cap = g_table.size() ? g_table.size() * 2 : 256;
    // Move the old entries out, then reinsert.
    old.resize(g_table.size());
    if (g_table.size()) std::memcpy(old.data(), g_table.data(), sizeof(Entry) * g_table.size());
    g_table.clear();
    g_table.resize(cap);
    for (const Entry& e : old) {
        if (!e.used) continue;
        std::uint32_t i = hash_key(e.key) & (cap - 1);
        while (g_table[i].used) i = (i + 1) & (cap - 1);
        g_table[i] = e;
    }
}

// ---- GL -> Vulkan enums -------------------------------------------------------------------------
VkBlendFactor blend_factor(GLenum f) {
    switch (f) {
        case GL_ZERO: return VK_BLEND_FACTOR_ZERO;
        case GL_ONE: return VK_BLEND_FACTOR_ONE;
        case GL_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GL_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GL_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case GL_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case GL_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case GL_CONSTANT_ALPHA: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case GL_ONE_MINUS_CONSTANT_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    }
}

VkBlendOp blend_op(GLenum e) {
    switch (e) {
        case GL_FUNC_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
        case GL_FUNC_REVERSE_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case GL_MIN: return VK_BLEND_OP_MIN;
        case GL_MAX: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

// GL_NEVER..GL_ALWAYS (0x200..0x207) and VK_COMPARE_OP_NEVER..ALWAYS (0..7) are in the same order.
VkCompareOp compare_op(GLenum f) { return VkCompareOp(f - GL_NEVER); }

// GL_CLEAR..GL_SET (0x1500..0x150F) -> VkLogicOp: same 16 operations, Vulkan orders them by truth table too.
VkLogicOp logic_op(GLenum op) {
    static constexpr VkLogicOp kOps[16] = {
        VK_LOGIC_OP_CLEAR, VK_LOGIC_OP_AND, VK_LOGIC_OP_AND_REVERSE, VK_LOGIC_OP_COPY,
        VK_LOGIC_OP_AND_INVERTED, VK_LOGIC_OP_NO_OP, VK_LOGIC_OP_XOR, VK_LOGIC_OP_OR,
        VK_LOGIC_OP_NOR, VK_LOGIC_OP_EQUIVALENT, VK_LOGIC_OP_INVERT, VK_LOGIC_OP_OR_REVERSE,
        VK_LOGIC_OP_COPY_INVERTED, VK_LOGIC_OP_OR_INVERTED, VK_LOGIC_OP_NAND, VK_LOGIC_OP_SET};
    return kOps[(op - GL_CLEAR) & 15];
}

VkPrimitiveTopology topology(GLenum mode) {
    switch (mode) {
        case GL_LINES: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case GL_LINE_STRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case GL_TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case GL_TRIANGLE_FAN: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;  // GL_QUADS through the quad index buffer (D53)
    }
}

std::uint32_t env_source(GLenum s) {
    switch (s) {
        case GL_TEXTURE: return 0;
        case GL_TEXTURE0: return 1;
        case GL_TEXTURE1: return 2;
        case GL_CONSTANT: return 3;
        case GL_PRIMARY_COLOR: return 4;
        default: return 5;  // GL_PREVIOUS
    }
}
std::uint32_t env_combine(GLenum c) { return c == GL_REPLACE ? 0 : c == GL_MODULATE ? 1 : 2; }

// ENV bit layout: ff.frag.
std::uint32_t env_bits(const TexEnv& e) {
    if (e.mode == GL_MODULATE) return 0;
    if (e.mode == GL_REPLACE) return 1;
    std::uint32_t v = 2 | env_combine(e.combine_rgb) << 2 | env_combine(e.combine_alpha) << 4;
    for (std::uint32_t i = 0; i < 3; ++i) {
        v |= env_source(e.src_rgb[i]) << (6 + 3 * i);
        v |= env_source(e.src_alpha[i]) << (15 + 3 * i);
        v |= std::uint32_t(e.op_rgb[i] == GL_SRC_ALPHA) << (24 + i);
    }
    return v;
}

// ---- vertex formats (glspec30 table 2.4: vertex / texcoord cast, normal / color normalize) -----------------
VkFormat attr_format(GLenum type, std::uint32_t size, bool normalize) {
    // [size - 1] for UNORM SNORM USCALED SSCALED (8 / 16 bit) and SFLOAT (32 bit).
    static constexpr VkFormat k8[4][4] = {
        {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_USCALED, VK_FORMAT_R8_SSCALED},
        {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8_SSCALED},
        {VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8_SSCALED},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_SSCALED}};
    static constexpr VkFormat k16[4][4] = {
        {VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_USCALED, VK_FORMAT_R16_SSCALED},
        {VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16_SSCALED},
        {VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16_USCALED,
         VK_FORMAT_R16G16B16_SSCALED},
        {VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_USCALED,
         VK_FORMAT_R16G16B16A16_SSCALED}};
    static constexpr VkFormat kF[4] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT,
                                VK_FORMAT_R32G32B32A32_SFLOAT};
    static_assert(VK_FORMAT_R32G32B32A32_SFLOAT < 256);
    if (size < 1 || size > 4) return VK_FORMAT_UNDEFINED;
    const std::uint32_t kind = (normalize ? 0u : 2u);  // + 1 when signed
    switch (type) {
        case GL_FLOAT: return kF[size - 1];
        case GL_UNSIGNED_BYTE: return k8[size - 1][kind];
        case GL_BYTE: return k8[size - 1][kind + 1];
        case GL_UNSIGNED_SHORT: return k16[size - 1][kind];
        case GL_SHORT: return k16[size - 1][kind + 1];
        default: return VK_FORMAT_UNDEFINED;  // 32-bit integers: Vulkan has no format converting them to float
    }
}

std::uint8_t g_fmt_support[256];  // 0 unknown, 1 vertex buffer, 2 no
[[gnu::noinline]] std::uint8_t query_format(VkFormat f) {
    VkFormatProperties fp{};
    vk::vkd.vkGetPhysicalDeviceFormatProperties(vk::core.gpu, f, &fp);
    return (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
}
bool vertex_format_ok(VkFormat f) {
    if (f == VK_FORMAT_UNDEFINED) return false;
    std::uint8_t& c = g_fmt_support[f];
    if (!c) [[unlikely]] c = query_format(f);
    return c == 1;
}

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

bool cap_on(const State& s, int c) { return s.enables & (1u << c); }
// A unit textures only with a complete texture bound (glspec30 3.9.14; S7).
bool unit_on(const State& s, int u) {
    return (s.unit[u].enables & kUnitTexture2D) && texture_usable(s.unit[u].texture);
}

}  // namespace

// ---- render passes ------------------------------------------------------------------------------
std::uint32_t pass_class(VkFormat color, VkFormat depth) {
    for (std::uint32_t i = 0; i < g_n_classes; ++i)
        if (g_classes[i].color == color && g_classes[i].depth == depth) return i;
    if (g_n_classes == kMaxPassClasses) return kMaxPassClasses;
    g_classes[g_n_classes] = PassClass{color, depth, {}};
    return g_n_classes++;
}

VkRenderPass render_pass(std::uint32_t cls, bool offscreen, bool depth_store, VkAttachmentLoadOp color_load,
                         VkAttachmentLoadOp depth_load) {
    PassClass& c = g_classes[cls];
    VkRenderPass& rp = c.rp[offscreen][depth_store][color_load][depth_load];
    if (!rp) [[unlikely]] rp = create_render_pass(c, offscreen, depth_store, color_load, depth_load);
    return rp;
}

// ---- shared objects -----------------------------------------------------------------------------
bool ff_init() {
    if (ff.layout) return true;
    const VkPhysicalDeviceLimits& lim = vk::core.props.limits;
    if (lim.maxPushConstantsSize < sizeof(PushBlock) || lim.maxVertexInputAttributes < 2 * kArrayCount ||
        lim.maxVertexInputBindings < 2 * kArrayCount || lim.maxBoundDescriptorSets < 2) {
        ORIONVK_LOGE("device limits too small for the fixed-function pipeline");
        return false;
    }
    const VkDevice dev = vk::core.device;
    VkDescriptorSetLayoutBinding ub[2]{};
    for (std::uint32_t i = 0; i < 2; ++i)
        ub[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
                 VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 2;
    li.pBindings = ub;
    VkDescriptorSetLayoutBinding tb{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kUnits, VK_SHADER_STAGE_FRAGMENT_BIT,
                                    nullptr};
    VkDescriptorSetLayoutCreateInfo lt{};
    lt.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lt.bindingCount = 1;
    lt.pBindings = &tb;
    bool ok = vk::vkd.vkCreateDescriptorSetLayout(dev, &li, nullptr, &ff.ubo_layout) == VK_SUCCESS &&
              vk::vkd.vkCreateDescriptorSetLayout(dev, &lt, nullptr, &ff.tex_layout) == VK_SUCCESS;
    const VkDescriptorSetLayout sets[2] = {ff.ubo_layout, ff.tex_layout};
    VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushBlock)};
    VkPipelineLayoutCreateInfo pl{};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 2;
    pl.pSetLayouts = sets;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pr;
    ok = ok && vk::vkd.vkCreatePipelineLayout(dev, &pl, nullptr, &ff.layout) == VK_SUCCESS;
    ff.vert = make_module(shaders::kFfVert, sizeof shaders::kFfVert);
    ff.wide = make_module(shaders::kFfWideVert, sizeof shaders::kFfWideVert);
    ff.frag = make_module(shaders::kFfFrag, sizeof shaders::kFfFrag);
    ff.clear_vert = make_module(shaders::kClearVert, sizeof shaders::kClearVert);
    ff.clear_frag = make_module(shaders::kClearFrag, sizeof shaders::kClearFrag);
    VkPipelineCacheCreateInfo pc{};
    pc.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pc.initialDataSize = g_seed_size;
    pc.pInitialData = g_seed;
    ok = ok && ff.vert && ff.wide && ff.frag && ff.clear_vert && ff.clear_frag &&
         vk::vkd.vkCreatePipelineCache(dev, &pc, nullptr, &ff.cache) == VK_SUCCESS;
    if (!ok) {
        ORIONVK_LOGE("fixed-function pipeline objects could not be created");
        ff_shutdown();
        return false;
    }
    return true;
}

void ff_shutdown() {
    const VkDevice dev = vk::core.device;
    if (!dev) return;
    for (Entry& e : g_table)
        if (e.used && e.pipeline) vk::vkd.vkDestroyPipeline(dev, e.pipeline, nullptr);
    g_table.reset();
    g_count = 0;
    for (std::uint32_t c = 0; c < g_n_classes; ++c) {
        for (VkPipeline& p : g_clear[c]) {
            if (p) vk::vkd.vkDestroyPipeline(dev, p, nullptr);
            p = VK_NULL_HANDLE;
        }
        for (auto& a : g_classes[c].rp)
            for (auto& b : a)
                for (auto& row : b)
                    for (VkRenderPass& rp : row)
                        if (rp) vk::vkd.vkDestroyRenderPass(dev, rp, nullptr);
    }
    g_n_classes = 0;
    if (ff.cache) vk::vkd.vkDestroyPipelineCache(dev, ff.cache, nullptr);
    const VkShaderModule mods[] = {ff.vert, ff.wide, ff.frag, ff.clear_vert, ff.clear_frag};
    for (VkShaderModule m : mods)
        if (m) vk::vkd.vkDestroyShaderModule(dev, m, nullptr);
    if (ff.layout) vk::vkd.vkDestroyPipelineLayout(dev, ff.layout, nullptr);
    if (ff.ubo_layout) vk::vkd.vkDestroyDescriptorSetLayout(dev, ff.ubo_layout, nullptr);
    if (ff.tex_layout) vk::vkd.vkDestroyDescriptorSetLayout(dev, ff.tex_layout, nullptr);
    ff = FfObjects{};
    std::memset(g_fmt_support, 0, sizeof g_fmt_support);
}

std::size_t ff_cache_data(void* out, std::size_t capacity) {
    if (!ff.cache) return 0;
    std::size_t size = 0;
    vk::vkd.vkGetPipelineCacheData(vk::core.device, ff.cache, &size, nullptr);
    if (!out) return size;
    if (capacity < size) return 0;
    return vk::vkd.vkGetPipelineCacheData(vk::core.device, ff.cache, &size, out) == VK_SUCCESS ? size : 0;
}

void ff_cache_seed(const void* data, std::size_t size) {
    g_seed = data;
    g_seed_size = size;
}

std::uint32_t ff_pipeline_count() { return g_count; }

VkPipeline ff_pipeline(const PipelineKey& k) {
    if (g_count * 2 >= g_table.size()) [[unlikely]] grow_table();
    const std::uint32_t mask = g_table.size() - 1;
    std::uint32_t i = hash_key(k) & mask;
    for (;; i = (i + 1) & mask) {
        Entry& e = g_table[i];
        if (!e.used) break;
        if (std::memcmp(&e.key, &k, sizeof k) == 0) return e.pipeline;
    }
    // Miss (D63): create now. A failure is cached too, so it is not retried every draw.
    Entry& e = g_table[i];
    e.key = k;
    e.pipeline = create_pipeline(k);
    e.used = true;
    ++g_count;
    return e.pipeline;
}

VkPipeline clear_pipeline(std::uint32_t cls, std::uint32_t color_mask) {
    VkPipeline& p = g_clear[cls][color_mask & 15];
    if (p) return p;
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = ff.clear_vert;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = ff.clear_frag;
    st[0].pName = st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = color_mask & 15;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{};
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = ff.layout;
    ci.renderPass = render_pass(cls, false, false, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    if (vk::vkd.vkCreateGraphicsPipelines(vk::core.device, ff.cache, 1, &ci, nullptr, &p) != VK_SUCCESS) {
        ORIONVK_LOGE("clear pipeline creation failed");
        p = VK_NULL_HANDLE;
    }
    return p;
}

// ---- keys -----------------------------------------------------------------------------------------------
void key_state(const State& s, PipelineKey& k) {
    const Raster& r = s.raster;
    // Vertex stage. Lighting-only bits are left out when lighting is off (one key per visible behavior).
    std::uint32_t vs = 0;
    if (cap_on(s, kCapLighting)) {
        vs |= kVsLighting;
        const bool front_tracked = s.lighting.cm_face != GL_BACK;  // one-sided lighting uses the front material
        if (cap_on(s, kCapColorMaterial) && front_tracked) {
            vs |= kVsColorMaterial;
            if (s.lighting.cm_mode == GL_AMBIENT) vs |= kVsCmAmbientOnly;
        }
        if (cap_on(s, kCapNormalize)) vs |= kVsNormalize;
        else if (cap_on(s, kCapRescaleNormal)) vs |= kVsRescale;
        vs |= ((s.enables >> kCapLight0) & 0xFF) * kVsLight0;
    }
    std::uint32_t tex = 0, fs = 0;
    for (int u = 0; u < kUnits; ++u) {
        k.env[u] = 0;
        if (!unit_on(s, u)) continue;
        tex |= kTexUnit0 << u;
        fs |= kFsUnit0 << u;
        tex |= std::uint32_t((s.unit[u].enables >> 1) & 15) << (u * 4);  // TEXTURE_GEN_S..Q (EYE_LINEAR only)
        k.env[u] = env_bits(s.unit[u].env);
    }
    if (cap_on(s, kCapFog)) {
        fs |= kFsFog;
        fs |= (s.fog.mode == GL_LINEAR ? 0u : s.fog.mode == GL_EXP ? 1u : 2u) << kFsFogModeShift;
    }
    fs |= (cap_on(s, kCapAlphaTest) ? r.alpha_func - GL_NEVER : kAlphaAlways) << kFsAlphaFuncShift;
    if (r.shade_model == GL_FLAT) fs |= kFsFlat;
    k.vs = vs;
    k.tex = tex;
    k.fs = fs;
    // Per-fragment operations.
    std::uint32_t blend = 0, misc = std::uint32_t(r.color_mask) << kMiscColorMaskShift;
    if (cap_on(s, kCapColorLogicOp) && vk::core.features.logic_op && !force_no_logic_op) {
        misc |= kMiscLogicOp | std::uint32_t(logic_op(r.logic_op)) << kMiscLogicOpShift;  // replaces blending (4.1.11)
    } else if (cap_on(s, kCapBlend)) {
        blend = 1 | std::uint32_t(blend_factor(r.blend_src_rgb)) << 1 | std::uint32_t(blend_factor(r.blend_dst_rgb)) << 6 |
                std::uint32_t(blend_factor(r.blend_src_alpha)) << 11 |
                std::uint32_t(blend_factor(r.blend_dst_alpha)) << 16 | std::uint32_t(blend_op(r.blend_equation)) << 21;
    }
    if (cap_on(s, kCapDepthTest)) {  // with the test disabled the depth buffer is not updated either (4.1.6)
        misc |= kMiscDepthTest | std::uint32_t(compare_op(r.depth_func)) << kMiscDepthFuncShift;
        if (r.depth_mask) misc |= kMiscDepthWrite;
    }
    if (cap_on(s, kCapCullFace)) {
        const std::uint32_t cull = r.cull_mode == GL_FRONT ? VK_CULL_MODE_FRONT_BIT
                                   : r.cull_mode == GL_BACK ? VK_CULL_MODE_BACK_BIT
                                                            : VK_CULL_MODE_FRONT_AND_BACK;
        misc |= cull << kMiscCullShift;
    }
    if (cap_on(s, kCapPolygonOffsetFill)) misc |= kMiscDepthBias;
    k.blend = blend;
    k.misc = misc;
    k.blend_const = 0;
}

bool key_geometry(const State& s, const Geometry& g, bool wide, PipelineKey& k) {
    constexpr std::uint32_t kGeoVs = kVsHasNormal | kVsHasColor | (15u * kVsHasTex0) | kVsColor3;
    std::uint32_t vs = k.vs & ~kGeoVs;
    const VkPrimitiveTopology topo = topology(g.mode);
    const bool tri = topo >= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    // Topology-dependent fields: culling and polygon offset apply to polygons only (3.6), wide lines are
    // rasterized as triangles but are not polygons.
    std::uint32_t misc = k.misc & ~((3u << kMiscCullShift) | (7u << kMiscTopologyShift) | kMiscWide);
    if (!tri) misc &= ~kMiscDepthBias;
    if (tri) misc |= k.misc & (3u << kMiscCullShift);
    misc |= std::uint32_t(topo) << kMiscTopologyShift;
    if (wide) misc |= kMiscWide;
    VertexInputKey& vi = k.vi;
    std::memset(&vi, 0, sizeof vi);
    vi.n_bindings = g.n_bindings;
    for (int b = 0; b < g.n_bindings; ++b) {
        if (g.bind[b].stride > vk::core.props.limits.maxVertexInputBindingStride || g.bind[b].stride > 0xFFFF) {
            log_once("vertex stride above maxVertexInputBindingStride: draw dropped");
            return false;
        }
        vi.stride[b] = std::uint16_t(g.bind[b].stride);
    }
    for (int i = 0; i < kArrayCount; ++i) {
        VertexInputKey::Attr& at = vi.attr[i];
        at = {0, VK_FORMAT_R8_UNORM, 0};  // absent: a 1-byte read of binding 0, never used by the shader
        if (!(g.attr_mask & (1u << i))) continue;
        // Attributes the shader would not read stay absent (fewer keys).
        if (i == kArrayNormal && !(vs & kVsLighting)) continue;
        if (i >= kArrayTexCoord0 && !unit_on(s, i - kArrayTexCoord0)) continue;
        const VertexAttr& a = g.attr[i];
        const bool normalize = i == kArrayNormal || i == kArrayColor;
        VkFormat f = attr_format(a.type, a.size, normalize);
        if (!vertex_format_ok(f)) {
            // 3-component 8/16-bit normals and colors: read 4 components when that stays inside the stride.
            const std::uint32_t cs = type_size(a.type);
            const bool can_widen = normalize && a.size == 3 && cs < 4 &&
                                   a.offset + 4 * cs <= g.bind[a.binding].stride;
            f = can_widen ? attr_format(a.type, 4, true) : VK_FORMAT_UNDEFINED;
            if (!vertex_format_ok(f)) {
                log_once("vertex format not supported by the device: draw dropped");
                return false;
            }
            if (i == kArrayColor) vs |= kVsColor3;
        }
        at = {a.binding, std::uint8_t(f), std::uint16_t(a.offset)};
        if (i == kArrayNormal) vs |= kVsHasNormal;
        else if (i == kArrayColor) vs |= kVsHasColor;
        else if (i >= kArrayTexCoord0) vs |= kVsHasTex0 << (i - kArrayTexCoord0);
    }
    k.vs = vs;
    k.misc = misc;
    return true;
}

void key_logic_emulation(const State& s, PipelineKey& k) {
    // D67: s | ~d = 1 (1 - d) + d s for a binary source s. The shader writes 1, the blend adds d * constant.
    const float* c = s.color;
    bool binary = true;
    for (int i = 0; i < 4; ++i) binary &= c[i] == 0.f || c[i] == 1.f;
    const bool uniform = !(k.vs & (kVsHasColor | kVsLighting)) && !(k.fs & (15u * kFsUnit0));
    if (s.raster.logic_op != GL_OR_REVERSE || !binary || !uniform) {
        log_once("logic op without device support: drawn without it (D67)");
        return;
    }
    k.fs |= kFsLogicEmu;
    const std::uint32_t f = 1 | std::uint32_t(VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR) << 1 |
                            std::uint32_t(VK_BLEND_FACTOR_CONSTANT_COLOR) << 6 |
                            std::uint32_t(VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA) << 11 |
                            std::uint32_t(VK_BLEND_FACTOR_CONSTANT_ALPHA) << 16 | std::uint32_t(VK_BLEND_OP_ADD) << 21;
    k.blend = f;
    k.blend_const = 0;
    for (int i = 0; i < 4; ++i) k.blend_const |= std::uint32_t(c[i] == 1.f ? 255 : 0) << (8 * i);
}

// ---- blocks ---------------------------------------------------------------------------------------------
void write_push(const State& s, PushBlock& p) {
    std::memcpy(p.mv, modelview_top(s).m, sizeof p.mv);
    std::memcpy(p.color, s.color, sizeof p.color);
    p.normal_ref[0] = s.normal[0];
    p.normal_ref[1] = s.normal[1];
    p.normal_ref[2] = s.normal[2];
    p.normal_ref[3] = s.raster.alpha_ref;
    std::memcpy(p.tex0, s.unit[0].texcoord, sizeof p.tex0);
    std::memcpy(p.tex1, s.unit[1].texcoord, sizeof p.tex1);
}

void write_xform(const State& s, const float rot[4], XformBlock& x) {
    // proj = C * P, with C applied after the GL projection: z' = (z + w) / 2 (GL [-1, 1] -> Vulkan [0, 1]) and
    // (x, y) through the target's 2x2 `rot`: on the default framebuffer the pre-rotation (D20) times the y flip
    // (GL window y up -> Vulkan framebuffer y down), on an offscreen target the identity (D73). Column by column,
    // no temporary matrix (no stack array on the draw path).
    const float* p = s.projection[s.projection_depth].m;
    for (int j = 0; j < 4; ++j) {
        const float px = p[j * 4], py = p[j * 4 + 1], pz = p[j * 4 + 2], pw = p[j * 4 + 3];
        x.proj[j * 4 + 0] = rot[0] * px + rot[1] * py;
        x.proj[j * 4 + 1] = rot[2] * px + rot[3] * py;
        x.proj[j * 4 + 2] = 0.5f * pz + 0.5f * pw;
        x.proj[j * 4 + 3] = pw;
    }
    for (int u = 0; u < kUnits; ++u) std::memcpy(x.texm[u], s.unit[u].tex_stack[s.unit[u].tex_depth].m, 64);
    std::memcpy(x.tex2, s.unit[2].texcoord, sizeof x.tex2);
    std::memcpy(x.tex3, s.unit[3].texcoord, sizeof x.tex3);
    std::memcpy(x.rot, rot, sizeof x.rot);
    // Aliased lines (3.5.2): width rounded to the nearest integer, at least 1.
    float w = float(int(s.raster.line_width + 0.5f));
    if (w < 1.f) w = 1.f;
    x.vp[0] = float(s.viewport[2]);
    x.vp[1] = float(s.viewport[3]);
    x.vp[2] = w;
    x.vp[3] = 0.f;
}

void target_matrix(vk::Rotation r, bool flip, float out[4]) {
    if (!flip) {
        out[0] = out[3] = 1.f;
        out[1] = out[2] = 0.f;
        return;
    }
    const vk::ClipRotation cr = vk::clip_rotation(r);  // R * diag(1, -1)
    out[0] = cr.m[0];
    out[1] = -cr.m[1];
    out[2] = cr.m[2];
    out[3] = -cr.m[3];
}

void write_env(const State& s, EnvBlock& e) {
    const Lighting& l = s.lighting;
    for (int i = 0; i < kLights; ++i) {
        std::memcpy(e.light_amb[i], l.light[i].ambient, 16);
        std::memcpy(e.light_diff[i], l.light[i].diffuse, 16);
        std::memcpy(e.light_pos[i], l.light[i].position, 16);
    }
    std::memcpy(e.model_amb, l.model_ambient, 16);
    std::memcpy(e.mat_amb, l.mat_ambient[0], 16);
    std::memcpy(e.mat_diff, l.mat_diffuse[0], 16);
    std::memcpy(e.fog_color, s.fog.color, 16);
    const float range = s.fog.end - s.fog.start;
    e.fog[0] = s.fog.density;
    e.fog[1] = s.fog.start;
    e.fog[2] = s.fog.end;
    e.fog[3] = range != 0.f ? 1.f / range : 0.f;  // e = s: undefined (3.11)
    for (int u = 0; u < kUnits; ++u) {
        std::memcpy(e.env_color[u], s.unit[u].env.color, 16);
        e.env_scale[u][0] = s.unit[u].env.rgb_scale;
        e.env_scale[u][1] = s.unit[u].env.alpha_scale;
        e.env_scale[u][2] = e.env_scale[u][3] = 0.f;
        for (int c = 0; c < 4; ++c) std::memcpy(e.eye_plane[u * 4 + c], s.unit[u].eye_plane[c], 16);
    }
}

}  // namespace orionvk::gl
